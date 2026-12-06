// VR output (OpenXR, D3D11) and VR controller input.
// The game renders D3D9 -> dgVoodoo2 -> D3D11; we hook the final IDXGISwapChain::Present, copy the
// back buffer into an OpenXR swapchain and show it as a virtual screen (theater mode).
#include "common.h"
#include "net.h"
#include "bossmode.h"
#include "vricons.h"
#include "vrprompts.h"
#include "serverbrowser.h"
#include "menuroom.h"
#include "vrmath.h"
#include <d3d11.h>
#include <d3d10.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <vector>
#include <atomic>
#include <unordered_map>
#include "MinHook.h"
#pragma comment(lib, "advapi32.lib")   // the OpenXR runtime lookup (registry)

#define XR_CHECK(call) do { XrResult _r = (call); if (XR_FAILED(_r)) { Log("vr: %s failed: %d", #call, (int)_r); return false; } } while (0)

template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

// ---------------------------------------------------------------------------------------------
// Shared pad state
static std::mutex g_padMutex;
static VRPadState g_pad;

void VRGetPad(VRPadState& out)
{
    std::lock_guard<std::mutex> lock(g_padMutex);
    out = g_pad;
}

// ---------------------------------------------------------------------------------------------
// Blit: back buffer -> OpenXR swapchain image (handles format / size / gamma differences, and
// exact tangent-space reprojection from UE3's levelled symmetric frustum to the headset's native
// asymmetric eye FOV + head roll so OpenXR receives unmodified views[i].pose and views[i].fov).
struct EyeReproj {
    float tL, tR, tU, tD;              // headset's native eye FOV tangents (from xrLocateViews)
    float cosRoll, sinRoll;            // roll removed by LevelOrientation
    float invRenderTanH, invRenderTanV;// 1 / UE3 rendered symmetric half-tangents
    float uvScale;                     // 1.0 for scene; hudScale for eye HUD markers
};

static const char* kBlitHLSL = R"(
Texture2D src : register(t0);
SamplerState smp : register(s0);
cbuffer C : register(b0) {
    float4 mode;     // x=linearize, y=hud, z=reproj, w=scope (0 normal, 1 scope, 2 reticle crop)
    float4 uvRect;   // scope/crop: (u0, v0, du, dv); reproj: (tL, tR, tU, tD)
    float4 reprojA;  // (cosRoll, sinRoll, invRenderTanH, invRenderTanV)
    float4 reprojB;  // (uvScale, 0, 0, 0)
};
void VS(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {
    uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 PS(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float linearize = mode.x, hud = mode.y, reproj = mode.z, scope = mode.w;
    if (scope > 1.5) {   // a part of the HUD as it is (the crosshair layer's middle for the VR reticle: round)
        if (length(uv - 0.5) > 0.49) return float4(0, 0, 0, 0);
        uv = uvRect.xy + uv * uvRect.zw;
    }
    else if (scope > 0.5) {
        // sniper scope: a round lens showing part of the eye image (uvRect = offset, size), thin crosshair
        float r = length(uv - 0.5);
        if (r > 0.5) return float4(0, 0, 0, 0);
        float3 c = src.Sample(smp, uvRect.xy + uv * uvRect.zw).rgb;
        float2 d = abs(uv - 0.5);
        if ((min(d.x, d.y) < 0.004 && r > 0.03 && r < 0.42) || r > 0.47) c = 0;
        if (linearize > 0.5) c = pow(abs(c), 2.2);
        return float4(c, 1);
    }
    else if (reproj > 0.5) {
        // Native-FOV + roll reprojection from UE3's levelled symmetric backbuffer into the eye's exact OpenXR frustum.
        float tx = lerp(uvRect.x, uvRect.y, uv.x);
        float ty = lerp(uvRect.z, uvRect.w, uv.y);
        float xLvl = tx * reprojA.x - ty * reprojA.y;
        float yLvl = tx * reprojA.y + ty * reprojA.x;
        uv = float2(0.5 + 0.5 * xLvl * reprojA.z * reprojB.x, 0.5 - 0.5 * yLvl * reprojA.w * reprojB.x);
        if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0)
            return hud > 0.5 ? float4(0, 0, 0, 0) : float4(0, 0, 0, 1);
    }
    float4 s = src.Sample(smp, uv);
    float3 c = s.rgb;
    float a = 1;
    // a HUD layer: drawn onto transparent black with SRCALPHA/INVSRCALPHA, so rgb is premultiplied and alpha ends
    // up as a*a; additive elements may leave alpha at 0, so their brightness counts as coverage
    if (hud > 0.5) a = saturate(max(sqrt(saturate(s.a)), max(c.r, max(c.g, c.b))));
    if (linearize > 0.5) c = pow(abs(c), 2.2);
    return float4(c, a);
}
)";

struct Blitter {
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11SamplerState* smp = nullptr;
    ID3D11Buffer* cb = nullptr;   // 64 bytes: mode, uvRect, reprojA, reprojB
    ID3D11BlendState* over = nullptr;   // premultiplied "over" (the HUD drawn onto an eye image)
    ID3D11DeviceContext* dc = nullptr;  // reused deferred context (avoids per-draw allocation churn on 32-bit VA)

    bool Init(ID3D11Device* dev)
    {
        HMODULE dcMod = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = dcMod ? (pD3DCompile)GetProcAddress(dcMod, "D3DCompile") : nullptr;
        if (!compile) { Log("vr: d3dcompiler_47.dll not available"); return false; }
        ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
        if (FAILED(compile(kBlitHLSL, strlen(kBlitHLSL), "blit", nullptr, nullptr, "VS", "vs_4_0", 0, 0, &vsb, &err)) ||
            FAILED(compile(kBlitHLSL, strlen(kBlitHLSL), "blit", nullptr, nullptr, "PS", "ps_4_0", 0, 0, &psb, &err))) {
            Log("vr: shader compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
            SafeRelease(err); SafeRelease(vsb); SafeRelease(psb);
            return false;
        }
        dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
        dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
        vsb->Release(); psb->Release();
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        dev->CreateSamplerState(&sd, &smp);
        D3D11_BUFFER_DESC bd = { 64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
        dev->CreateBuffer(&bd, nullptr, &cb);
        D3D11_BLEND_DESC bl = {};
        bl.RenderTarget[0] = { TRUE, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_ZERO, D3D11_BLEND_ONE,
                               D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL };
        dev->CreateBlendState(&bl, &over);
        HRESULT hr = dev->CreateDeferredContext(0, &dc);
        if (FAILED(hr)) Log("vr: CreateDeferredContext failed (%08lX)", (unsigned long)hr);
        return vs && ps && smp && cb;
    }

    // Draws on a deferred context so the game's immediate-context state is untouched.
    void Draw(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11ShaderResourceView* srv, ID3D11RenderTargetView* rtv,
              UINT w, UINT h, bool linearize, bool hud = false, const float* scopeRect = nullptr,
              bool blend = false,   // a HUD layer drawn over the image there (an eye's / subtitles over HUD)
              bool crop = false,    // scopeRect is a part of the HUD to show as it is (no lens)
              float scale = 1.0f,   // drawn into a centred part of the target: this part of its width and height
              const EyeReproj* reproj = nullptr,
              const D3D11_VIEWPORT* customVp = nullptr,
              bool clearTarget = false)
    {
        if (!srv || !rtv) return;
        ID3D11DeviceContext* ctx = dc;
        bool tempCtx = false;
        if (!ctx) {
            if (FAILED(dev->CreateDeferredContext(0, &ctx)) || !ctx) {
                static bool logged;
                if (!logged) { Log("vr: Blitter::Draw: CreateDeferredContext failed"); logged = true; }
                return;
            }
            tempCtx = true;
        }
        float consts[16] = {
            linearize ? 1.0f : 0.0f, hud ? 1.0f : 0.0f, reproj ? 1.0f : 0.0f, crop ? 2.0f : scopeRect ? 1.0f : 0.0f,
            0, 0, 1, 1,
            1, 0, 1, 1,
            1, 0, 0, 0
        };
        if (scopeRect) {
            for (int i = 0; i < 4; i++) consts[4 + i] = scopeRect[i];
        } else if (reproj) {
            consts[4] = reproj->tL; consts[5] = reproj->tR; consts[6] = reproj->tU; consts[7] = reproj->tD;
            consts[8] = reproj->cosRoll; consts[9] = reproj->sinRoll;
            consts[10] = reproj->invRenderTanH; consts[11] = reproj->invRenderTanV;
            consts[12] = reproj->uvScale;
        }
        ctx->UpdateSubresource(cb, 0, nullptr, consts, 0, 0);
        D3D11_VIEWPORT vp = customVp ? *customVp : D3D11_VIEWPORT{ w * (1.0f - scale) * 0.5f, h * (1.0f - scale) * 0.5f, w * scale, h * scale, 0, 1 };
        ctx->RSSetViewports(1, &vp);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        if (clearTarget) {
            const float zero[4] = { 0, 0, 0, 0 };
            ctx->ClearRenderTargetView(rtv, zero);
        }
        if (blend) ctx->OMSetBlendState(over, nullptr, 0xFFFFFFFF);
        else ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetShaderResources(0, 1, &srv);
        ctx->PSSetSamplers(0, 1, &smp);
        ctx->PSSetConstantBuffers(0, 1, &cb);
        ctx->Draw(3, 0);
        ID3D11CommandList* cl = nullptr;
        HRESULT hr = ctx->FinishCommandList(FALSE, &cl);
        if (SUCCEEDED(hr) && cl) {
            imm->ExecuteCommandList(cl, TRUE);
            cl->Release();
        } else {
            static bool logged;
            if (!logged) { Log("vr: Blitter::Draw: FinishCommandList failed (%08lX)", (unsigned long)hr); logged = true; }
        }
        if (tempCtx) ctx->Release();
    }

    void Reset()
    {
        SafeRelease(dc);
        SafeRelease(over);
        SafeRelease(cb);
        SafeRelease(smp);
        SafeRelease(ps);
        SafeRelease(vs);
    }
};

// World-space 3D additive VFX renderer for Destroyer Boss Mode (laser beam, plasma/tank tracers,
// ---------------------------------------------------------------------------------------------
// OpenXR session
enum Btn { kA, kB, kX, kY, kLClick, kRClick, kMenu, kBtnCount };

struct XR {
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace localSpace = XR_NULL_HANDLE;
    int64_t format = 0;
    bool linearize = false;
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    bool running = false;
    bool failed = false;

    ID3D11Device* device = nullptr;
    Blitter blit;

    // input
    XrActionSet actionSet = XR_NULL_HANDLE;
    XrAction stick[2] = {}, trigger[2] = {}, grip[2] = {}, btn[kBtnCount] = {};
    XrAction aimPose[2] = {}, gripPose[2] = {};
    XrAction triggerTouch[2] = {}, thumbTouch[2] = {};   // finger curls of the empty hands
    XrSpace aimSpace[2] = {}, gripSpace[2] = {};
    XrSpace viewSpace = {};   // the head: vehicle aiming
    XrSpace stageSpace = {};  // the play area, its origin on the floor (may be missing)
    bool hasCylinder = false;
    XrPath hand[2] = {};
    XrAction haptic = XR_NULL_HANDLE;   // per hand (subaction paths)
    DWORD menuDownAt = 0;
    bool menuWasDown = false;
    int backPulse = 0, startPulse = 0;
    // gestures and two-handed weapons
    int meleePulse = 0;
    DWORD meleeAt = 0;
    bool twoHand = false;
    bool raised = false;      // weapon in the ready position: in front of the face, along the gaze
    bool leftGripHeld = false;
    bool gripHeld[2] = {};    // a squeeze that already did something (a new one is needed to grab)
    bool pullSqueeze[2] = {}; // this squeeze pulled a pickup (no weapon wheel for it)
    WORD prevButtons = 0;
    DWORD gripAt[2] = {};     // grip squeezed since
    DWORD bAt = 0;            // B held since (VR layout: second ability / the weapon wheel)
    bool bHeld = false;       // ... long enough: the wheel (no tap)
    int bPulse = 0;           // a tap of B (or wrist watch tile 0): the main ability (RB) for a few updates
    int lbPulse = 0;          // wrist watch tile 1: the second ability (LB) for a few updates
    int stickDir = 0;         // the right stick held up (1) or down (-1) - not sideways (VR layout: weapon up / down)
    int exitPulse = 0;        // the game's use button (X) for a few updates: off a mounted turret
    DWORD throwAt = 0;        // grenade throw gesture
    int throwPulse = 0;
    bool grenade = false;     // a grip holds a grenade from the pouch (grenades.cpp)
    int grenadeHand = 0;
    bool grenadeArmed = false;
    DWORD grenadeAt = 0;      // a grenade was last taken or held then (no melee during the throw and just after)
    bool fireWas = false;
    bool use[2] = {};         // a grip squeeze that is the game's use button (X) while held
};
static XR xr;
static std::atomic<int64_t> g_lastDisplayTime;   // predicted display time of the last frame (hand/eye poses)

static XrPath Path(const char* s)
{
    XrPath p = XR_NULL_PATH;
    xrStringToPath(xr.instance, s, &p);
    return p;
}

static bool CreateAction(XrActionType type, const char* name, XrAction* out, bool perHand)
{
    XrActionCreateInfo ci = { XR_TYPE_ACTION_CREATE_INFO };
    ci.actionType = type;
    strcpy_s(ci.actionName, name);
    strcpy_s(ci.localizedActionName, name);
    if (perHand) { ci.countSubactionPaths = 2; ci.subactionPaths = xr.hand; }
    XR_CHECK(xrCreateAction(xr.actionSet, &ci, out));
    return true;
}

static void SuggestBindings(const char* profile, const std::vector<std::pair<XrAction, const char*>>& b)
{
    std::vector<XrActionSuggestedBinding> sb;
    for (auto& e : b) if (e.first) sb.push_back({ e.first, Path(e.second) });
    XrInteractionProfileSuggestedBinding s = { XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING };
    s.interactionProfile = Path(profile);
    s.suggestedBindings = sb.data();
    s.countSuggestedBindings = (uint32_t)sb.size();
    XrResult r = xrSuggestInteractionProfileBindings(xr.instance, &s);
    Log("vr: bindings for %s: %d", profile, (int)r);
}

static bool InitInput()
{
    XrActionSetCreateInfo ai = { XR_TYPE_ACTION_SET_CREATE_INFO };
    strcpy_s(ai.actionSetName, "gameplay");
    strcpy_s(ai.localizedActionSetName, "Gameplay");
    XR_CHECK(xrCreateActionSet(xr.instance, &ai, &xr.actionSet));
    xr.hand[0] = Path("/user/hand/left");
    xr.hand[1] = Path("/user/hand/right");
    const char* names[2] = { "left", "right" };
    for (int h = 0; h < 2; h++) {
        char n[64];
        sprintf_s(n, "%s_stick", names[h]);   if (!CreateAction(XR_ACTION_TYPE_VECTOR2F_INPUT, n, &xr.stick[h], false)) return false;
        sprintf_s(n, "%s_trigger", names[h]); if (!CreateAction(XR_ACTION_TYPE_FLOAT_INPUT, n, &xr.trigger[h], false)) return false;
        sprintf_s(n, "%s_grip", names[h]);    if (!CreateAction(XR_ACTION_TYPE_FLOAT_INPUT, n, &xr.grip[h], false)) return false;
        sprintf_s(n, "%s_aim_pose", names[h]);  if (!CreateAction(XR_ACTION_TYPE_POSE_INPUT, n, &xr.aimPose[h], false)) return false;
        sprintf_s(n, "%s_grip_pose", names[h]); if (!CreateAction(XR_ACTION_TYPE_POSE_INPUT, n, &xr.gripPose[h], false)) return false;
    }
    for (int h = 0; h < 2; h++) {
        char n[64];
        sprintf_s(n, "%s_trigger_touch", names[h]); if (!CreateAction(XR_ACTION_TYPE_BOOLEAN_INPUT, n, &xr.triggerTouch[h], false)) xr.triggerTouch[h] = XR_NULL_HANDLE;
        sprintf_s(n, "%s_thumb_touch", names[h]);   if (!CreateAction(XR_ACTION_TYPE_BOOLEAN_INPUT, n, &xr.thumbTouch[h], false)) xr.thumbTouch[h] = XR_NULL_HANDLE;
    }
    const char* bn[kBtnCount] = { "button_a", "button_b", "button_x", "button_y", "left_stick_click", "right_stick_click", "menu" };
    for (int i = 0; i < kBtnCount; i++)
        if (!CreateAction(XR_ACTION_TYPE_BOOLEAN_INPUT, bn[i], &xr.btn[i], false)) return false;
    if (!CreateAction(XR_ACTION_TYPE_VIBRATION_OUTPUT, "haptic", &xr.haptic, true)) xr.haptic = XR_NULL_HANDLE;

    SuggestBindings("/interaction_profiles/oculus/touch_controller", {
        { xr.stick[0], "/user/hand/left/input/thumbstick" }, { xr.stick[1], "/user/hand/right/input/thumbstick" },
        { xr.trigger[0], "/user/hand/left/input/trigger/value" }, { xr.trigger[1], "/user/hand/right/input/trigger/value" },
        { xr.grip[0], "/user/hand/left/input/squeeze/value" }, { xr.grip[1], "/user/hand/right/input/squeeze/value" },
        { xr.btn[kA], "/user/hand/right/input/a/click" }, { xr.btn[kB], "/user/hand/right/input/b/click" },
        { xr.btn[kX], "/user/hand/left/input/x/click" }, { xr.btn[kY], "/user/hand/left/input/y/click" },
        { xr.btn[kLClick], "/user/hand/left/input/thumbstick/click" }, { xr.btn[kRClick], "/user/hand/right/input/thumbstick/click" },
        { xr.btn[kMenu], "/user/hand/left/input/menu/click" },
        { xr.triggerTouch[0], "/user/hand/left/input/trigger/touch" }, { xr.triggerTouch[1], "/user/hand/right/input/trigger/touch" },
        { xr.thumbTouch[0], "/user/hand/left/input/thumbstick/touch" }, { xr.thumbTouch[0], "/user/hand/left/input/thumbrest/touch" },
        { xr.thumbTouch[0], "/user/hand/left/input/x/touch" }, { xr.thumbTouch[0], "/user/hand/left/input/y/touch" },
        { xr.thumbTouch[1], "/user/hand/right/input/thumbstick/touch" }, { xr.thumbTouch[1], "/user/hand/right/input/thumbrest/touch" },
        { xr.thumbTouch[1], "/user/hand/right/input/a/touch" }, { xr.thumbTouch[1], "/user/hand/right/input/b/touch" },
        { xr.aimPose[0], "/user/hand/left/input/aim/pose" }, { xr.aimPose[1], "/user/hand/right/input/aim/pose" },
        { xr.gripPose[0], "/user/hand/left/input/grip/pose" }, { xr.gripPose[1], "/user/hand/right/input/grip/pose" },
        { xr.haptic, "/user/hand/left/output/haptic" }, { xr.haptic, "/user/hand/right/output/haptic" },
    });
    SuggestBindings("/interaction_profiles/valve/index_controller", {
        { xr.stick[0], "/user/hand/left/input/thumbstick" }, { xr.stick[1], "/user/hand/right/input/thumbstick" },
        { xr.trigger[0], "/user/hand/left/input/trigger/value" }, { xr.trigger[1], "/user/hand/right/input/trigger/value" },
        { xr.grip[0], "/user/hand/left/input/squeeze/value" }, { xr.grip[1], "/user/hand/right/input/squeeze/value" },
        { xr.btn[kA], "/user/hand/right/input/a/click" }, { xr.btn[kB], "/user/hand/right/input/b/click" },
        { xr.btn[kX], "/user/hand/left/input/a/click" }, { xr.btn[kY], "/user/hand/left/input/b/click" },
        { xr.btn[kLClick], "/user/hand/left/input/thumbstick/click" }, { xr.btn[kRClick], "/user/hand/right/input/thumbstick/click" },
        { xr.btn[kMenu], "/user/hand/left/input/trackpad/force" },
        { xr.triggerTouch[0], "/user/hand/left/input/trigger/touch" }, { xr.triggerTouch[1], "/user/hand/right/input/trigger/touch" },
        { xr.thumbTouch[0], "/user/hand/left/input/thumbstick/touch" }, { xr.thumbTouch[0], "/user/hand/left/input/trackpad/touch" },
        { xr.thumbTouch[0], "/user/hand/left/input/a/touch" }, { xr.thumbTouch[0], "/user/hand/left/input/b/touch" },
        { xr.thumbTouch[1], "/user/hand/right/input/thumbstick/touch" }, { xr.thumbTouch[1], "/user/hand/right/input/trackpad/touch" },
        { xr.thumbTouch[1], "/user/hand/right/input/a/touch" }, { xr.thumbTouch[1], "/user/hand/right/input/b/touch" },
        { xr.aimPose[0], "/user/hand/left/input/aim/pose" }, { xr.aimPose[1], "/user/hand/right/input/aim/pose" },
        { xr.gripPose[0], "/user/hand/left/input/grip/pose" }, { xr.gripPose[1], "/user/hand/right/input/grip/pose" },
        { xr.haptic, "/user/hand/left/output/haptic" }, { xr.haptic, "/user/hand/right/output/haptic" },
    });
    SuggestBindings("/interaction_profiles/microsoft/motion_controller", {
        { xr.stick[0], "/user/hand/left/input/thumbstick" }, { xr.stick[1], "/user/hand/right/input/thumbstick" },
        { xr.trigger[0], "/user/hand/left/input/trigger/value" }, { xr.trigger[1], "/user/hand/right/input/trigger/value" },
        { xr.grip[0], "/user/hand/left/input/squeeze/click" }, { xr.grip[1], "/user/hand/right/input/squeeze/click" },
        { xr.btn[kA], "/user/hand/right/input/trackpad/click" }, { xr.btn[kB], "/user/hand/right/input/menu/click" },
        { xr.btn[kX], "/user/hand/left/input/trackpad/click" }, { xr.btn[kY], "/user/hand/left/input/thumbstick/click" },
        { xr.btn[kLClick], "/user/hand/left/input/thumbstick/click" }, { xr.btn[kRClick], "/user/hand/right/input/thumbstick/click" },
        { xr.btn[kMenu], "/user/hand/left/input/menu/click" },
        { xr.aimPose[0], "/user/hand/left/input/aim/pose" }, { xr.aimPose[1], "/user/hand/right/input/aim/pose" },
        { xr.gripPose[0], "/user/hand/left/input/grip/pose" }, { xr.gripPose[1], "/user/hand/right/grip/pose" },
        { xr.haptic, "/user/hand/left/output/haptic" }, { xr.haptic, "/user/hand/right/output/haptic" },
    });
    SuggestBindings("/interaction_profiles/khr/simple_controller", {
        { xr.trigger[0], "/user/hand/left/input/select/click" }, { xr.trigger[1], "/user/hand/right/input/select/click" },
        { xr.btn[kMenu], "/user/hand/left/input/menu/click" },
        { xr.aimPose[0], "/user/hand/left/input/aim/pose" }, { xr.aimPose[1], "/user/hand/right/input/aim/pose" },
        { xr.gripPose[0], "/user/hand/left/input/grip/pose" }, { xr.gripPose[1], "/user/hand/right/input/grip/pose" },
        { xr.haptic, "/user/hand/left/output/haptic" }, { xr.haptic, "/user/hand/right/output/haptic" },
    });

    XrSessionActionSetsAttachInfo at = { XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO };
    at.countActionSets = 1;
    at.actionSets = &xr.actionSet;
    XR_CHECK(xrAttachSessionActionSets(xr.session, &at));

    for (int h = 0; h < 2; h++) {
        XrActionSpaceCreateInfo sci = { XR_TYPE_ACTION_SPACE_CREATE_INFO };
        sci.poseInActionSpace.orientation.w = 1.0f;
        sci.action = xr.aimPose[h];
        if (XR_FAILED(xrCreateActionSpace(xr.session, &sci, &xr.aimSpace[h]))) xr.aimSpace[h] = XR_NULL_HANDLE;
        sci.action = xr.gripPose[h];
        if (XR_FAILED(xrCreateActionSpace(xr.session, &sci, &xr.gripSpace[h]))) xr.gripSpace[h] = XR_NULL_HANDLE;
    }
    Log("vr: hand pose spaces %s", xr.aimSpace[1] ? "ok" : "unavailable");
    XrReferenceSpaceCreateInfo vci = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    vci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    vci.poseInReferenceSpace.orientation.w = 1.0f;
    if (XR_FAILED(xrCreateReferenceSpace(xr.session, &vci, &xr.viewSpace))) xr.viewSpace = XR_NULL_HANDLE;
    vci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;   // the floor: the player's height (T-pose calibration)
    if (XR_FAILED(xrCreateReferenceSpace(xr.session, &vci, &xr.stageSpace))) xr.stageSpace = XR_NULL_HANDLE;
    return true;
}

// Pose of a hand space in LOCAL space at the given time.
static bool LocateHand(XrSpace s, XrTime t, XrPosef& out)
{
    if (!s) return false;
    XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
    if (XR_FAILED(xrLocateSpace(s, xr.localSpace, t, &loc))) return false;
    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    if ((loc.locationFlags & need) != need) return false;
    out = loc.pose;
    return true;
}

static float GetFloat(XrAction a)
{
    XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
    gi.action = a;
    XrActionStateFloat s = { XR_TYPE_ACTION_STATE_FLOAT };
    xrGetActionStateFloat(xr.session, &gi, &s);
    return s.isActive ? s.currentState : 0.0f;
}

static bool GetBool(XrAction a)
{
    XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
    gi.action = a;
    XrActionStateBoolean s = { XR_TYPE_ACTION_STATE_BOOLEAN };
    xrGetActionStateBoolean(xr.session, &gi, &s);
    return s.isActive && s.currentState;
}

// a touch sensor: -1 = the controller has none (the action is not bound)
static int GetTouch(XrAction a)
{
    if (!a) return -1;
    XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
    gi.action = a;
    XrActionStateBoolean s = { XR_TYPE_ACTION_STATE_BOOLEAN };
    if (XR_FAILED(xrGetActionStateBoolean(xr.session, &gi, &s)) || !s.isActive) return -1;
    return s.currentState ? 1 : 0;
}

// How bent the fingers of an empty hand are (0 = straight, 1 = closed): index, middle, ring, thumb. The trigger
// bends the index (resting on it: a little; lifted off: pointing), the grip the middle and ring fingers, and the
// thumb lies down while it touches the stick, the buttons or the thumb rest (lifted: thumbs up).
static float g_fingers[2][4] = { { 0.3f, 0.2f, 0.2f, 1.0f }, { 0.3f, 0.2f, 0.2f, 1.0f } };

static void UpdateFingers()
{
    for (int h = 0; h < 2; h++) {
        float trig = GetFloat(xr.trigger[h]), grip = GetFloat(xr.grip[h]);
        int tt = GetTouch(xr.triggerTouch[h]), th = GetTouch(xr.thumbTouch[h]);
        float index = trig > 0.02f ? 0.35f + 0.65f * trig : (tt == 0 ? 0.0f : 0.3f);
        float rest = 0.15f + 0.85f * grip;
        float thumb = th == 0 ? 0.0f : 1.0f;
        float want[4] = { index, rest, rest, thumb };
        for (int k = 0; k < 4; k++) g_fingers[h][k] += (want[k] - g_fingers[h][k]) * 0.5f;   // (a little smoothing)
    }
}

void VRFingerCurls(int hand, float out[4])
{
    for (int k = 0; k < 4; k++) out[k] = g_fingers[hand & 1][k];
}

static XrVector2f GetStick(XrAction a)
{
    XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
    gi.action = a;
    XrActionStateVector2f s = { XR_TYPE_ACTION_STATE_VECTOR2F };
    xrGetActionStateVector2f(xr.session, &gi, &s);
    return s.isActive ? s.currentState : XrVector2f{ 0, 0 };
}

// Radial inner deadzone + outer saturation threshold: avoids sticky cross-deadzone axes and lets circular-gate
// or slightly worn VR thumbsticks (e.g. 12 o'clock droop on Pico 4) reach full 32767 speed and menu response.
static void StickToShorts(XrVector2f s, SHORT& outX, SHORT& outY)
{
    float dz = std::min(std::max(g_cfg.stickDeadzone, 0.0f), 0.70f);
    float outer = std::min(std::max(g_cfg.stickOuterDeadzone, dz + 0.10f), 1.0f);
    float r = sqrtf(s.x * s.x + s.y * s.y);
    if (r <= dz || r < 1e-5f) { outX = 0; outY = 0; return; }
    float mag = (r - dz) / (outer - dz);
    if (mag > 1.0f) mag = 1.0f;
    float ux = s.x / r, uy = s.y / r;
    int ix = (int)lroundf(ux * mag * 32767.0f);
    int iy = (int)lroundf(uy * mag * 32767.0f);
    outX = (SHORT)std::min(std::max(ix, -32767), 32767);
    outY = (SHORT)std::min(std::max(iy, -32767), 32767);
}

static std::mutex g_hapticMutex;
static DWORD g_hapticBusyUntil[2];      // high-priority pulse end time per hand (low-priority game rumble yields)
static DWORD g_offHandSuppressUntil;    // briefly suppress game XInput gunfire rumble on the free off-hand during 1-handed shots
static int   g_offHandSuppressHand = -1;
static DWORD g_lastShotAt;
static DWORD g_lastHitAt;
static DWORD g_pendingHitAt;            // deferred hit-confirmation tick so hitscan hits feel distinct from recoil
static float g_rumbleLeft, g_rumbleRight;
static DWORD g_rumbleAt;
static DWORD g_rumbleSentAt;
static bool  g_rumbleActive;

static void ApplyHaptic(int hand, float amplitude, float seconds, float frequency, bool highPriority)
{
    if (hand < 0 || hand > 1 || !xr.running || !xr.haptic) return;
    amplitude = std::min(std::max(amplitude, 0.0f), 1.0f);
    seconds = std::min(std::max(seconds, 0.005f), 2.0f);
    if (amplitude <= 0.001f) return;
    DWORD now = GetTickCount();
    std::lock_guard<std::mutex> lock(g_hapticMutex);
    if (!highPriority && (int)(g_hapticBusyUntil[hand] - now) > 0) return;
    XrHapticVibration v = { XR_TYPE_HAPTIC_VIBRATION };
    v.amplitude = amplitude;
    v.duration = (XrDuration)(seconds * 1e9);
    v.frequency = frequency;
    XrHapticActionInfo hi = { XR_TYPE_HAPTIC_ACTION_INFO };
    hi.action = xr.haptic;
    hi.subactionPath = xr.hand[hand];
    xrApplyHapticFeedback(xr.session, &hi, (const XrHapticBaseHeader*)&v);
    if (highPriority) {
        DWORD until = now + (DWORD)(seconds * 1000.0f) + 10;
        if ((int)(until - g_hapticBusyUntil[hand]) > 0) g_hapticBusyUntil[hand] = until;
    }
}

void VRHapticEx(int hand, float amplitude, float seconds, float frequency)
{
    ApplyHaptic(hand, amplitude, seconds, frequency, true);
}

void VRHaptic(int hand, float amplitude, float seconds)
{
    ApplyHaptic(hand, amplitude, seconds, XR_FREQUENCY_UNSPECIFIED, true);
}

static Vec3f g_gripPos[2], g_aimPos[2], g_aimFwd[2];   // LOCAL space, refreshed by UpdateGestures
static volatile DWORD g_abilityAt;                     // last ability button press (IK yields the arms)

static float g_meleeDir[2];
static float g_handSpeed[2];   // each hand's speed (m/s), last input update

bool VRTwoHanded() { return xr.twoHand; }

// "Empty hand" chosen on the right hand's wheel: the gun is put away (hidden, does not fire), the hand is free like the
// left one (grenades, pulling things, fingers). Choosing a weapon or the melee weapon there ends it.
static bool g_rightEmpty;
static std::atomic<bool> g_wristEmptyRight{ false };
static std::atomic<int>  g_wristDockHoverHand{ -1 };
static std::atomic<DWORD> g_wristGrabFlashAt{ 0 };
// The gun can be taken into the left hand from its wheel - mirrored: it leaves the right hand, which is then free.
static int g_gunHand = 1;
int VRGunHand()
{
    if (IKPawnIsVehicle()) return 1;
    int gh = (g_gunHand == 0) ? 0 : 1;
    if (gh == 1 && (g_rightEmpty || g_wristEmptyRight.load(std::memory_order_relaxed) || CameraClimbHandActive(1))) return -1;
    if (gh == 0 && CameraClimbHandActive(0)) return -1;
    return gh;
}
bool VRRightEmpty() { return VRGunHand() != 1; }
void VRDebugPutAway(int on) { if (g_gunHand == 1) g_rightEmpty = on != 0; Log("debug: right hand %s", g_rightEmpty ? "empty" : "holds the gun"); }
static int GunIdx() { return g_gunHand == 0 && !IKPawnIsVehicle() ? 0 : 1; }   // the controller that aims the gun

static void FireHitPulse(DWORD now)
{
    (void)now;
    float s = std::min(std::max(g_cfg.hitHapticsStrength, 0.0f), 1.0f);
    if (s <= 0.0f || !xr.running) return;
    float amp = std::min(1.0f, 0.60f * s);
    int gun = GunIdx();
    ApplyHaptic(gun, amp, 0.030f, 320.0f, true);
    if (g_cfg.weaponHaptics >= 2)
        ApplyHaptic(gun ^ 1, amp * 0.70f, 0.030f, 320.0f, true);
    if (g_cfg.logFps)
        Log("haptic: hit hand=%d%s amp=%.2f dur=30ms freq=320Hz", gun, g_cfg.weaponHaptics >= 2 ? "+off" : "", amp);
}

// ---- Stage 4.1: Physical weapon recoil impulse bridge (fed by VRHapticShot + debug recoiltest) ----
static std::atomic<unsigned> g_shotRecoilSeq{ 0 };
static std::atomic<float>    g_shotRecoilMul{ 1.0f };

void VRDebugRecoil(float mul)
{
    g_shotRecoilMul.store(mul > 0.05f ? std::min(mul, 3.0f) : 1.0f, std::memory_order_relaxed);
    g_shotRecoilSeq.fetch_add(1, std::memory_order_release);
    Log("vr: debug recoil kick (mul=%.2f)", g_shotRecoilMul.load(std::memory_order_relaxed));
}

void VRHapticShot(const wchar_t* cls, bool vehicle, bool turret)
{
    // Record physical VR weapon recoil kick on every live robot-form shot (even if weaponHaptics == 0)
    if (!vehicle && !turret) {
        float rMul = 1.0f;
        if (cls) {
            if (wcsstr(cls, L"Repair") || wcsstr(cls, L"Heal")) rMul = 0.0f;
            else if (wcsstr(cls, L"Rocket") || wcsstr(cls, L"Bazooka") || wcsstr(cls, L"Plasma") ||
                     wcsstr(cls, L"Cannon") || wcsstr(cls, L"GrenadeLauncher") || wcsstr(cls, L"Thermo") ||
                     wcsstr(cls, L"Fusion") || wcsstr(cls, L"Mortar") || wcsstr(cls, L"Missile")) rMul = 1.65f;
            else if (wcsstr(cls, L"Shotgun") || wcsstr(cls, L"Sniper") || wcsstr(cls, L"NullRay") || wcsstr(cls, L"Eliminator")) rMul = 1.50f;
            else if (wcsstr(cls, L"Pistol") || wcsstr(cls, L"Burst")) rMul = 0.85f;
        }
        if (rMul > 0.01f) {
            g_shotRecoilMul.store(rMul, std::memory_order_relaxed);
            g_shotRecoilSeq.fetch_add(1, std::memory_order_release);
        }
    }
    if (g_cfg.weaponHaptics <= 0 || g_cfg.weaponHapticsStrength <= 0.0f || !xr.running) return;
    float amp = vehicle ? 0.62f : 0.55f;
    float dur = vehicle ? 0.045f : 0.036f;
    float freq = vehicle ? 160.0f : 190.0f;
    if (cls) {
        if (wcsstr(cls, L"Rocket") || wcsstr(cls, L"Bazooka") || wcsstr(cls, L"Plasma") ||
            wcsstr(cls, L"Cannon") || wcsstr(cls, L"GrenadeLauncher") || wcsstr(cls, L"Thermo") ||
            wcsstr(cls, L"Fusion") || wcsstr(cls, L"Mortar") || wcsstr(cls, L"Missile")) {
            amp = 0.95f; dur = 0.085f; freq = 120.0f;
        } else if (turret || wcsstr(cls, L"Shotgun") || wcsstr(cls, L"Sniper") ||
                   wcsstr(cls, L"NullRay") || wcsstr(cls, L"Eliminator") ||
                   wcsstr(cls, L"Turret") || wcsstr(cls, L"Mounted")) {
            amp = 0.85f; dur = 0.065f; freq = 150.0f;
        } else if (wcsstr(cls, L"Pistol") || wcsstr(cls, L"Burst")) {
            amp = 0.70f; dur = 0.048f; freq = 175.0f;
        } else if (wcsstr(cls, L"Repair") || wcsstr(cls, L"Heal")) {
            amp = 0.28f; dur = 0.075f; freq = 260.0f;
        }
    }
    float s = std::min(std::max(g_cfg.weaponHapticsStrength, 0.0f), 1.0f);
    amp = std::min(1.0f, amp * s);
    int gun = GunIdx();
    int off = gun ^ 1;
    ApplyHaptic(gun, amp, dur, freq, true);
    bool both = g_cfg.weaponHaptics >= 2;
    bool offHand = both || xr.twoHand || turret || vehicle;
    if (offHand) {
        float offAmp = both ? amp : amp * 0.65f;
        float offDur = both ? dur : dur * 0.90f;
        ApplyHaptic(off, offAmp, offDur, freq, true);
    }
    {
        std::lock_guard<std::mutex> lock(g_hapticMutex);
        DWORD now = GetTickCount();
        g_lastShotAt = now;
        if (!offHand) {
            g_offHandSuppressHand = off;
            g_offHandSuppressUntil = now + 180;
        } else {
            g_offHandSuppressHand = -1;
        }
    }
    if (g_cfg.logFps)
        Log("haptic: shot %ls hand=%d%s amp=%.2f dur=%.0fms freq=%.0fHz",
            cls ? cls : L"?", gun, offHand ? (both ? "+both" : "+off") : "", amp, dur * 1000.0f, freq);
}

void VRHapticHit()
{
    if (!g_cfg.hitHaptics || g_cfg.hitHapticsStrength <= 0.0f || !xr.running) return;
    DWORD now = GetTickCount();
    bool defer = false;
    {
        std::lock_guard<std::mutex> lock(g_hapticMutex);
        if (g_lastHitAt && now - g_lastHitAt < 45) return;
        g_lastHitAt = now;
        // If a weapon shot haptic just kicked off (<55 ms ago), defer the sharper hit tick slightly
        // so hitscan hits feel like a crisp "THUMP ... tick!" instead of overwriting the recoil kick.
        if (g_lastShotAt && now - g_lastShotAt < 55) {
            DWORD target = g_lastShotAt + 55;
            if ((int)(target - now) < 25) target = now + 25;
            g_pendingHitAt = target ? target : 1;
            defer = true;
        }
    }
    if (!defer) FireHitPulse(now);
}

void VRHapticGameRumble(float leftAmp, float rightAmp)
{
    std::lock_guard<std::mutex> lock(g_hapticMutex);
    g_rumbleLeft = leftAmp > 0.01f ? std::min(leftAmp, 1.0f) : 0.0f;
    g_rumbleRight = rightAmp > 0.01f ? std::min(rightAmp, 1.0f) : 0.0f;
    g_rumbleAt = GetTickCount();
}

static void VRUpdateHaptics(DWORD now, bool allowRumble)
{
    if (!xr.running || !xr.haptic) return;
    bool fireHit = false;
    float l = 0.0f, r = 0.0f;
    DWORD rAt = 0, offSuppressUntil = 0;
    int offSuppressHand = -1;
    {
        std::lock_guard<std::mutex> lock(g_hapticMutex);
        if (g_pendingHitAt && (int)(now - g_pendingHitAt) >= 0) {
            g_pendingHitAt = 0;
            fireHit = true;
        }
        l = g_rumbleLeft;
        r = g_rumbleRight;
        rAt = g_rumbleAt;
        offSuppressHand = g_offHandSuppressHand;
        offSuppressUntil = g_offHandSuppressUntil;
    }
    if (fireHit) FireHitPulse(now);

    bool active = allowRumble && g_cfg.gameRumble && g_cfg.gameRumbleStrength > 0.0f &&
                  (l > 0.02f || r > 0.02f) && (now - rAt < 350);
    if (active) {
        if (!g_rumbleActive && g_cfg.logFps)
            Log("haptic: game rumble L=%.2f R=%.2f", l, r);
        g_rumbleActive = true;
        if (now - g_rumbleSentAt >= 50) {
            g_rumbleSentAt = now;
            float s = std::min(std::max(g_cfg.gameRumbleStrength, 0.0f), 1.0f);
            bool skipL = (offSuppressHand == 0 && (int)(offSuppressUntil - now) > 0);
            bool skipR = (offSuppressHand == 1 && (int)(offSuppressUntil - now) > 0);
            if (l > 0.02f && !skipL) ApplyHaptic(0, l * s, 0.065f, 140.0f, false);
            if (r > 0.02f && !skipR) ApplyHaptic(1, r * s, 0.065f, 220.0f, false);
        }
    } else {
        g_rumbleActive = false;
    }
}

// Horizontal direction of a melee swing in the last few tenths of a second (OpenXR x/z), false if none.
bool VRMeleeSwing(float& x, float& z)
{
    if (!xr.meleeAt || GetTickCount() - xr.meleeAt > 350) return false;
    x = g_meleeDir[0];
    z = g_meleeDir[1];
    return x * x + z * z > 0.01f;
}
void VRDebugAbility() { g_abilityAt = GetTickCount(); }
DWORD VRAbilityPressedAt() { return g_abilityAt; }

// Physical controls in gameplay (render thread, once per presented frame):
// - a fast swing of either hand = melee (the game's melee button, right stick click), with a buzz;
// - left grip near the weapon's foregrip = two-handed hold (the left grip then is not the ability button);
// - weapon held two-handed or brought up to the eye = aiming (the game's zoom button: accuracy, no zoom in VR);
// - ability buttons (grips -> bumpers) let the arms play the ability's animation for a moment.
static bool WheelIsOpen();
static XrVector3f Rotate(const XrQuaternionf& q, XrVector3f v);
static Vec3f g_forePos;                     // the held weapon's front grip (LOCAL space)

static XrQuaternionf QuatMul(const XrQuaternionf& a, const XrQuaternionf& b)
{
    return { a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
             a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z };
}

// Rotation taking direction a onto direction b.
static XrQuaternionf QuatFromTo(Vec3f a, Vec3f b)
{
    float la = sqrtf(a.x * a.x + a.y * a.y + a.z * a.z), lb = sqrtf(b.x * b.x + b.y * b.y + b.z * b.z);
    if (la < 1e-4f || lb < 1e-4f) return { 0, 0, 0, 1 };
    a = { a.x / la, a.y / la, a.z / la };
    b = { b.x / lb, b.y / lb, b.z / lb };
    float d = a.x * b.x + a.y * b.y + a.z * b.z;
    if (d < -0.999f) return { 0, 0, 0, 1 };   // opposite: not a hold anyone does
    XrQuaternionf q = { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x, 1.0f + d };
    float l = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return { q.x / l, q.y / l, q.z / l, q.w / l };
}

// ---------------------------------------------------------------------------------------------
// How the gun sits in the right hand (ini GunGrip: a turn and a shift in the controller's aim axes), and its
// adjustment in the headset: hold the menu button - the gun stays where it is - put the hand where it should hold
// the gun (and the left hand on its front, grip squeezed, to set the two-handed grip too), pull the trigger.
static struct Calib {
    bool active = false;
    XrPosef aim = {};         // the right hand's (adjusted) aim pose when it started: the gun stays there
    XrVector3f grip = {};
    bool triggerWas = false;
} g_calib;

static XrQuaternionf QuatConj(const XrQuaternionf& q) { return { -q.x, -q.y, -q.z, q.w }; }

// ---- Setup mode (hold the menu button 1.5 s in gameplay; again to save and leave). Per weapon (ini sections
// [Weapon.<name>@<character>], each character its own; one not set yet takes [Weapon.<name>], the last setup of that
// weapon on anyone): where the gun sits in the right hand (GunGrip - by default only its place, B turns the
// rotation on too), the two-handed zone on its front (Foregrip) and the aiming lens above the barrel (Scope: metres
// right, up, forward of the aim ray, and its size); for all: the grenade pouch. The zones are shown as green
// squares; the left grip takes one and puts it elsewhere. (The game's crosshair on the VR reticle always follows the
// barrel; only its size is a setting - ReticleSize on the settings page.)
struct WeaponSetup {
    std::wstring name, character;         // the weapon (its display name) and who holds it (IKCharacter)
    bool own = false;                     // read from the character's own section ([Weapon.<name>@<character>])
    bool grip = false, fore = false, scopeSet = false, gripL = false;   // set for this weapon (else the global ones)
    float gunGrip[7] = { 0, 0, 0, 1, 0, 0, 0 }, foregrip[3] = {}, scope[4] = {};
    float gunGripL[7] = { 0, 0, 0, 1, 0, 0, 0 };   // the gun in the left hand (GunGripL)
    bool stock = true;                    // has a butt for the shoulder stock (Stock=0/1; by default not pistols)
};
static WeaponSetup g_ws;                  // the weapon in hand
static struct Setup {
    bool active = false, rotate = false;
    int grab = -1;                        // the cube in the left hand (0 = the gun's front, 1 = the pouch)
    XrVector3f grabOffset = {}, cube[2] = {};
    bool rightWas = false, leftWas = false, aWas = false, bWas = false;
    bool waitRelease = false;             // guard against phantom click on the frame the menu opens
    bool weaponDirty = false;             // only write weapon/belt setup on close if actually edited
    DWORD openGuardUntil = 0;
    DWORD at = 0;
    XrPosef panel = {};                   // the instructions panel
    bool dirty = true;
} g_setup;
static bool g_settingsLoaded;

static void SetupToggle();
static void MenuSelectTab(int tab, bool resetToFirst);
static void UpdateSetup(XINPUT_GAMEPAD& p, const float grip[2], DWORD now);
static void UpdateSettingsPage(XrTime t, const XrPosef& head, DWORD now);
static const UINT kPanelW = 760, kPanelH = 540;   // Cybertronian VR settings / setup panel (1 px = 1 mm)
static int g_page = 1;   // setup panel: 1 = tabbed VR menu (first), 0 = weapon setup, 2 = VR controls guide
static struct Pointer { bool valid = false; float u = 0, v = 0; XrVector3f from = {}, to = {}; } g_pointer;   // the menu's ray
static DWORD g_tposeAt;      // T-pose calibration: the countdown ends then (0 = none)
static int g_tposeResult;    // 0 none, 1 measured, -1 not recognised
static DWORD g_setupEnteredAt;
static void TrackWeaponSetup();
static std::atomic<int> g_menuHand{ 1 };          // active laser hand (0=left, 1=right; auto-switches on hover)
static std::atomic<bool> g_menuVrBtnHover{ false };
static std::atomic<int> g_menuVrBtnClick{ 0 };    // 1 = VR Settings, 2 = Server Browser (Tab 6 view 0), 3 = VR Controls Guide
static std::atomic<bool> g_menuRayOnPanel{ false };
static std::atomic<float> g_menuWheelAcc{ 0.0f };
static std::atomic<int> g_dbgMenuReq{ 0 };        // 1=open, 2=close
static std::atomic<int> g_dbgMenuTab{ -1 };
static std::atomic<int> g_dbgNetView{ -1 };       // 0=servers, 1=host, 2=myserver
static int g_settingTab = 0, g_settingHoverTab = -1;
static int g_settingSel = 0, g_settingFirst = 0, g_settingHover = -1;
static bool g_settingHoverClose = false;
static int g_netView = 0, g_srvSel = 0, g_srvFirst = 0, g_srvHover = -1, g_srvHoverCtrl = -1;
static bool g_srvHoverJoin = false;
static DWORD g_lastSrvRefreshAt = 0;
static const wchar_t* g_settingNote = nullptr;
static const wchar_t* g_settingNoteEn = nullptr;
static DWORD g_settingNoteAt = 0;

static void MaybeAutoRefreshServers(DWORD now)
{
    if (g_settingTab == kVRMenuNetTab && g_netView == 0 &&
        (g_lastSrvRefreshAt == 0 || (int)(now - g_lastSrvRefreshAt) > 3000)) {
        g_lastSrvRefreshAt = now;
        NetUiRefreshServers();
    }
}

void VRDebugMenu(const char* cmd)
{
    if (!cmd) return;
    while (*cmd == ' ') cmd++;
    if (!strncmp(cmd, "open", 4)) g_dbgMenuReq = 1;
    else if (!strncmp(cmd, "close", 5)) g_dbgMenuReq = 2;
    else if (!strncmp(cmd, "controls", 8)) { g_page = 2; g_setup.dirty = true; g_dbgMenuReq = 1; }
    else if (!strncmp(cmd, "tab", 3)) {
        int t = atoi(cmd + 3);
        g_dbgMenuTab = t;
        g_dbgMenuReq = 1;
    }
}

void VRDebugNetView(int subView)
{
    g_dbgMenuTab = kVRMenuNetTab;
    g_dbgNetView = subView;
    g_dbgMenuReq = 1;
}

// How the gun sits in hand h: the right hand's GunGrip (this weapon's, else the global one); the left hand's own per
// weapon (GunGripL, set in the setup), or - not set yet - the right one mirrored.
static void GunGripFor(int h, float g[7])
{
    if (h == 1 && VRGunHand() < 0) { memcpy(g, g_cfg.emptyGripR, 7 * sizeof(float)); return; }   // the empty right hand: its own
    if (h == 0 && g_ws.gripL) { memcpy(g, g_ws.gunGripL, 7 * sizeof(float)); return; }
    memcpy(g, g_ws.grip ? g_ws.gunGrip : g_cfg.gunGrip, 7 * sizeof(float));
    if (h == 0) { g[1] = -g[1]; g[2] = -g[2]; g[4] = -g[4]; }
}

// The two-handed zone set in the headset (for the right hand): this weapon's, else the global one; none - the model's grip.
bool VRForegripSetting(float out[3])
{
    const float* f = g_ws.fore ? g_ws.foregrip : g_cfg.foregripSet ? g_cfg.foregrip : nullptr;
    if (f && out) memcpy(out, f, 3 * sizeof(float));
    return f != nullptr;
}

// The gun hand's aim pose (and grip position) with its grip placement applied - or the frozen one while adjusting.
static bool LocateRightAim(XrTime t, XrPosef& aim, XrVector3f* grip)
{
    if (g_calib.active) {
        aim = g_calib.aim;
        if (grip) *grip = g_calib.grip;
        return true;
    }
    int h = GunIdx();
    if (!LocateHand(xr.aimSpace[h], t, aim)) return false;
    XrPosef gp;
    if (grip) *grip = LocateHand(xr.gripSpace[h], t, gp) ? gp.position : aim.position;
    float g[7];   // qx qy qz qw tx ty tz
    GunGripFor(h, g);
    XrVector3f d = Rotate(aim.orientation, { g[4], g[5], g[6] });
    aim.position = { aim.position.x + d.x, aim.position.y + d.y, aim.position.z + d.z };
    if (grip) *grip = { grip->x + d.x, grip->y + d.y, grip->z + d.z };
    aim.orientation = QuatMul(aim.orientation, { g[0], g[1], g[2], g[3] });
    return true;
}

static void GripCalibrationToggle()
{
    XrTime t = g_lastDisplayTime.load();
    if (g_calib.active) { g_calib.active = false; Log("vr: grip adjustment cancelled"); return; }
    XrPosef aim;
    XrVector3f grip;
    if (!t || !LocateRightAim(t, aim, &grip)) return;
    g_calib.aim = aim;
    g_calib.grip = grip;
    g_calib.triggerWas = true;   // a trigger already held does not confirm
    g_calib.active = true;
    VRHaptic(0, 0.5f, 0.1f);
    VRHaptic(1, 0.5f, 0.1f);
    Log("vr: grip adjustment - move the hand to the gun's grip and pull the trigger");
}

static void GripCalibrationConfirm(bool leftOnGun)
{
    XrTime t = g_lastDisplayTime.load();
    XrPosef aim, gp, lp;
    if (!t || !LocateHand(xr.aimSpace[1], t, aim) || !LocateHand(xr.gripSpace[1], t, gp)) return;
    // new GunGrip: the raw hand now, adjusted, gives the frozen gun pose
    XrQuaternionf inv = QuatConj(aim.orientation);
    XrVector3f dt = Rotate(inv, { g_calib.grip.x - gp.position.x, g_calib.grip.y - gp.position.y, g_calib.grip.z - gp.position.z });
    XrQuaternionf r = QuatMul(inv, g_calib.aim.orientation);
    float* g = g_cfg.gunGrip;
    g[0] = r.x; g[1] = r.y; g[2] = r.z; g[3] = r.w; g[4] = dt.x; g[5] = dt.y; g[6] = dt.z;
    wchar_t buf[200];
    swprintf_s(buf, L"%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f", g[0], g[1], g[2], g[3], g[4], g[5], g[6]);
    std::wstring ini = ModDir() + L"twfcvr.ini";
    WritePrivateProfileStringW(L"VR", L"GunGrip", buf, ini.c_str());
    if (leftOnGun && LocateHand(xr.gripSpace[0], t, lp)) {
        // the left hand's place on the gun, relative to the right hand's grip in the gun's aim axes
        XrVector3f f = Rotate(QuatConj(g_calib.aim.orientation),
                              { lp.position.x - g_calib.grip.x, lp.position.y - g_calib.grip.y, lp.position.z - g_calib.grip.z });
        g_cfg.foregrip[0] = f.x; g_cfg.foregrip[1] = f.y; g_cfg.foregrip[2] = f.z;
        g_cfg.foregripSet = 1;
        swprintf_s(buf, L"%.4f,%.4f,%.4f", f.x, f.y, f.z);
        WritePrivateProfileStringW(L"VR", L"Foregrip", buf, ini.c_str());
    }
    g_calib.active = false;
    VRHaptic(1, 0.8f, 0.15f);
    Log("vr: grip saved (GunGrip %ls)%s", buf, leftOnGun ? " with the front grip" : "");
}

// debug: "calib" = hold the menu button, "calibok <left>" = pull the trigger
void VRDebugCalib(int confirm, int left)
{
    if (confirm) { if (g_calib.active) GripCalibrationConfirm(left != 0); }
    else GripCalibrationToggle();
}

// A mounted turret's handrails: two grips in front of the player, seated on the gun - they turn with it about the eyes,
// as the gun does in view (CameraTurretSeat). A squeeze at one holds it until let go; the held grips turn the gun by
// how far the hands went round the player since they took hold (both hands: the mean). The triggers stay as with a
// gun: the gun hand's fires, the other one is the game's aim (LT) - before, a holding hand's trigger fired, so both
// hands on the grips left no aim button. Let go, the gun stays aimed where it was (relative to the body: turning turns it too). (Tried: the grips as a
// lever pivoting ahead - raised, the gun down; the user asked for this way back.)
static const XrVector3f kTurretGrip[2] = { { -0.18f, -0.30f, -0.40f }, { 0.18f, -0.30f, -0.40f } };   // LOCAL, gun ahead
static const float kTurretGripHalf = 0.07f;   // half the grips' length
static struct {
    bool on;                       // on a mounted turret: the grips are there
    bool aimed;                    // ... and the aim is set (the gun as it was when mounted)
    int held[2] = { -1, -1 };      // the grip hand h holds, -1 none
    int hover = -1;                // a free hand is at this grip
    float yaw, pitch;              // the aim relative to the room (LOCAL: yaw + = left, pitch + = up; radians)
    float baseYaw, basePitch;      // ... when the holding hands last changed
    float handYaw[2], handPitch[2];   // ... and where those hands were then (round the player)
    XrQuaternionf seat = { 0, 0, 0, 1 };   // the gun as it is, as far as the eyes are seated: the grips turned so
} g_tg;

static XrQuaternionf YawPitchQuat(float yaw, float pitch)
{
    return QuatMul({ 0, sinf(yaw * 0.5f), 0, cosf(yaw * 0.5f) }, { sinf(pitch * 0.5f), 0, 0, cosf(pitch * 0.5f) });
}

// Grip g as it is drawn (LOCAL): its middle and the way up along it, turned with the gun.
static void TurretGripAt(int g, XrVector3f& mid, XrVector3f& up)
{
    mid = Rotate(g_tg.seat, kTurretGrip[g]);
    up = Rotate(g_tg.seat, { 0.0f, 1.0f, 0.0f });
}

// UpdateGestures: true while on a turret (its grips hold the hands that squeeze at them)
static bool UpdateTurretGrips(const float squeeze[2])
{
    float sy, sp, seated;
    if (!WeaponsOnTurret() || IKPawnIsVehicle() || !CameraTurretSeat(sy, sp, seated)) {
        g_tg.on = g_tg.aimed = false;
        g_tg.held[0] = g_tg.held[1] = g_tg.hover = -1;
        return false;
    }
    if (!g_tg.aimed) { g_tg.yaw = sy; g_tg.pitch = sp; g_tg.aimed = true; }
    g_tg.seat = YawPitchQuat(sy * seated, sp * seated);
    g_tg.on = true;
    bool changed = false;
    g_tg.hover = -1;
    for (int h = 0; h < 2; h++) {
        if (g_tg.held[h] >= 0) {
            if (squeeze[h] < 0.35f) { g_tg.held[h] = -1; changed = true; }
            continue;
        }
        int order[2] = { h, 1 - h };
        for (int oi = 0; oi < 2; oi++) {
            int g = order[oi];
            if (g_tg.held[1 - h] == g) continue;
            XrVector3f c = Rotate(g_tg.seat, kTurretGrip[g]);
            float dx = g_gripPos[h].x - c.x, dy = g_gripPos[h].y - c.y, dz = g_gripPos[h].z - c.z;
            // Stage 4.6: ergonomic grab zone (0.22 m XZ / 0.24 m Y) + chest-front comfort grab when squeezing on turret
            bool nearHandle = (dx * dx + dz * dz <= 0.22f * 0.22f && fabsf(dy) <= kTurretGripHalf + 0.17f);
            bool inFrontComfort = (oi == 0 && squeeze[h] > 0.6f &&
                                   g_gripPos[h].x * g_gripPos[h].x + g_gripPos[h].z * g_gripPos[h].z <= 0.72f * 0.72f &&
                                   g_gripPos[h].y > -0.65f && g_gripPos[h].y < 0.25f);
            if (!nearHandle && !inFrontComfort) continue;
            if (squeeze[h] > 0.6f) {   // (a squeeze already on - the one that got in - takes it too)
                g_tg.held[h] = g;
                changed = true;
                VRHaptic(h, 0.38f, 0.045f);
            } else if (nearHandle) {
                if (g_tg.hover != g) VRHaptic(h, 0.08f, 0.015f);
                g_tg.hover = g;
            }
            break;
        }
    }
    float hy[2], hp[2];
    for (int h = 0; h < 2; h++) {
        const Vec3f& p = g_gripPos[h];
        hy[h] = atan2f(-p.x, -p.z);
        hp[h] = atan2f(p.y, sqrtf(p.x * p.x + p.z * p.z));
    }
    if (changed) {   // the hands now holding take the gun as it is aimed
        g_tg.baseYaw = g_tg.yaw;
        g_tg.basePitch = g_tg.pitch;
        for (int h = 0; h < 2; h++) { g_tg.handYaw[h] = hy[h]; g_tg.handPitch[h] = hp[h]; }
    }
    int n = 0;
    float dy = 0.0f, dp = 0.0f;
    for (int h = 0; h < 2; h++)
        if (g_tg.held[h] >= 0) {
            dy += remainderf(hy[h] - g_tg.handYaw[h], 6.2831853f);
            dp += hp[h] - g_tg.handPitch[h];
            n++;
        }
    if (n) { g_tg.yaw = g_tg.baseYaw + dy / n; g_tg.pitch = g_tg.basePitch + dp / n; }
    CameraTurretClamp(g_tg.yaw, g_tg.pitch);
    return true;
}

// ---- How the gun is held (render thread, once per presented frame). With both hands it turns about the gun hand's
// grip so that its front grip lies in the other hand, its up kept the gun hand's - or, with a virtual stock (Gunstock,
// like Contractors): 1 = at the shoulder - brought near it looking along the barrel, the butt rests there (blended in
// as it nears): the front hand aims it, the gun hand only holds it (not pistols: no butt); 2 = about the front hand -
// the gun hand's sideways shake damped, both hands' jitter filtered, and brought up to the eye, the sights line up
// with it (within 14 degrees). WeaponSmoothing (0..10) then filters its turn, also held with one hand (a fast flick
// less). Kept as a change of the gun hand's pose (LOCAL space): its aim turned by rot about the grip, the grip moved
// by move - applied to the hands the game gets (LocateEyes) and to the aim ray (AimRay).
static struct GunPose {
    std::mutex mx;
    bool on = false;
    XrQuaternionf rot = { 0, 0, 0, 1 };
    XrVector3f move = {};
    XrTime t = 0;
    bool filtered = false, damped = false;
    XrQuaternionf smooth = { 0, 0, 0, 1 };   // the smoothed turn
    XrVector3f rear = {}, front = {};       // Gunstock 2: the hands, damped
    DWORD logAt = 0;
    // Stage 4.1: Physical VR weapon recoil state (spring-damped muzzle climb + kickback + subtle yaw)
    float recPitch = 0.0f, recPitchVel = 0.0f;
    float recBack  = 0.0f, recBackVel  = 0.0f;
    float recYaw   = 0.0f, recYawVel   = 0.0f;
    unsigned lastShotSeq = 0;
    DWORD lastKickAt = 0;
    unsigned rng = 0x5EED1234u;
} g_gp;

static XrVector3f VAdd(XrVector3f a, XrVector3f b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
static XrVector3f VSub(XrVector3f a, XrVector3f b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
static XrVector3f VMul(XrVector3f a, float k) { return { a.x * k, a.y * k, a.z * k }; }
static float VDot(XrVector3f a, XrVector3f b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static float VLen(XrVector3f a) { return sqrtf(VDot(a, a)); }
static XrVector3f VNorm(XrVector3f a) { float l = VLen(a); return l > 1e-6f ? VMul(a, 1.0f / l) : a; }
static XrVector3f VLerp(XrVector3f a, XrVector3f b, float k) { return VAdd(a, VMul(VSub(b, a), k)); }
static float Clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }
static float Smooth01(float v) { v = Clamp01(v); return v * v * (3.0f - 2.0f * v); }

static XrQuaternionf QuatSlerp(XrQuaternionf a, XrQuaternionf b, float k)
{
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0.0f) { b = { -b.x, -b.y, -b.z, -b.w }; d = -d; }
    float wa = 1.0f - k, wb = k;
    if (d < 0.9995f) {
        float th = acosf(d), s = sinf(th);
        wa = sinf((1.0f - k) * th) / s;
        wb = sinf(k * th) / s;
    }
    XrQuaternionf q = { a.x * wa + b.x * wb, a.y * wa + b.y * wb, a.z * wa + b.z * wb, a.w * wa + b.w * wb };
    float l = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return { q.x / l, q.y / l, q.z / l, q.w / l };
}

// The angle between two turns (degrees).
static float QuatAngleDeg(const XrQuaternionf& a, const XrQuaternionf& b)
{
    float d = fabsf(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
    return 2.0f * acosf(d > 1.0f ? 1.0f : d) * 57.29578f;
}

// The turn taking the local direction ld onto the world direction wd, the local up (0,1,0) as near the world's wu as
// it goes (false: a direction is zero or along its up).
static bool QuatAim(XrVector3f ld, XrVector3f wd, XrVector3f wu, XrQuaternionf& q)
{
    auto frame = [](XrVector3f d, XrVector3f u, XrVector3f f[3]) {
        if (VLen(d) < 1e-4f) return false;
        d = VNorm(d);
        u = VSub(u, VMul(d, VDot(u, d)));
        if (VLen(u) < 1e-3f) return false;
        u = VNorm(u);
        f[0] = d; f[1] = u; f[2] = { d.y * u.z - d.z * u.y, d.z * u.x - d.x * u.z, d.x * u.y - d.y * u.x };
        return true;
    };
    XrVector3f a[3], b[3];
    if (!frame(ld, { 0, 1, 0 }, a) || !frame(wd, wu, b)) return false;
    auto c = [](const XrVector3f& v, int i) { return i == 0 ? v.x : i == 1 ? v.y : v.z; };
    float m[3][3];   // b * a^T: each local axis a[k] onto the world's b[k]
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) m[i][j] = c(b[0], i) * c(a[0], j) + c(b[1], i) * c(a[1], j) + c(b[2], i) * c(a[2], j);
    float tr = m[0][0] + m[1][1] + m[2][2], s;
    if (tr > 0.0f) {
        s = sqrtf(tr + 1.0f) * 2.0f;
        q = { (m[2][1] - m[1][2]) / s, (m[0][2] - m[2][0]) / s, (m[1][0] - m[0][1]) / s, 0.25f * s };
    } else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) {
        s = sqrtf(1.0f + m[0][0] - m[1][1] - m[2][2]) * 2.0f;
        q = { 0.25f * s, (m[0][1] + m[1][0]) / s, (m[0][2] + m[2][0]) / s, (m[2][1] - m[1][2]) / s };
    } else if (m[1][1] > m[2][2]) {
        s = sqrtf(1.0f + m[1][1] - m[0][0] - m[2][2]) * 2.0f;
        q = { (m[0][1] + m[1][0]) / s, 0.25f * s, (m[1][2] + m[2][1]) / s, (m[0][2] - m[2][0]) / s };
    } else {
        s = sqrtf(1.0f + m[2][2] - m[0][0] - m[1][1]) * 2.0f;
        q = { (m[0][2] + m[2][0]) / s, (m[1][2] + m[2][1]) / s, 0.25f * s, (m[1][0] - m[0][1]) / s };
    }
    float l = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    q = { q.x / l, q.y / l, q.z / l, q.w / l };
    return true;
}

static void GunPoseOff()
{
    std::lock_guard<std::mutex> lk(g_gp.mx);
    g_gp.on = false;
    g_gp.filtered = g_gp.damped = false;
}

// The gun hand's aim pose and grip (LOCAL space) as the gun is held: the gun pose's change applied.
static void GunPoseApply(XrPosef& aim, XrVector3f& grip)
{
    XrQuaternionf r;
    XrVector3f m;
    {
        std::lock_guard<std::mutex> lk(g_gp.mx);
        if (!g_gp.on) return;
        r = g_gp.rot;
        m = g_gp.move;
    }
    XrVector3f d = Rotate(r, VSub(aim.position, grip));
    grip = VAdd(grip, m);
    aim.position = VAdd(grip, d);
    aim.orientation = QuatMul(r, aim.orientation);
}

static void UpdateGunPose(XrTime t, int G, int S, const Vec3f& fore, DWORD now)
{
    XrPosef aim, head;
    XrVector3f grip;
    if (VRGunHand() < 0 || WeaponsMeleeHeld() == G || WeaponsOnTurret() || IKPawnIsVehicle() || g_setup.active ||
        g_calib.active || !LocateRightAim(t, aim, &grip) || !xr.viewSpace || !LocateHand(xr.viewSpace, t, head)) {
        GunPoseOff();
        return;
    }
    float dt = g_gp.t && t > g_gp.t ? (float)((t - g_gp.t) * 1e-9) : 0.0f;
    g_gp.t = t;
    if (dt > 0.1f) dt = 0.1f;
    const XrQuaternionf q0 = aim.orientation;   // the gun as the gun hand holds it
    const XrVector3f up = { 0, 1, 0 }, ahead = { 0, 0, -1 };
    XrVector3f up0 = Rotate(q0, up);
    XrQuaternionf q = q0, plain = q0;
    XrVector3f at = grip;   // where the grip goes
    float wShoulder = 0.0f, wSight = 0.0f;
    int stock = 0;
    if (xr.twoHand) {
        XrVector3f rear = grip, front = { g_gripPos[S].x, g_gripPos[S].y, g_gripPos[S].z };
        XrVector3f lf = Rotate(QuatConj(q0), { fore.x - grip.x, fore.y - grip.y, fore.z - grip.z });   // the front grip (aim axes)
        if (QuatAim(lf, VSub(front, rear), up0, plain)) q = plain;
        // the shoulder and the eye on the gun hand's side (the head's heading: right = (-fz, 0, fx)); looking along it
        float side = G ? 1.0f : -1.0f;
        const XrQuaternionf& o = head.orientation;
        float fx = -2 * (o.x * o.z + o.y * o.w), fz = -(1 - 2 * (o.x * o.x + o.y * o.y));
        float fl = sqrtf(fx * fx + fz * fz);
        if (fl < 1e-3f) { fx = 0; fz = -1; } else { fx /= fl; fz /= fl; }
        const float* sh = g_cfg.stockShoulder;   // aside, up, back
        XrVector3f shoulder = { head.position.x - side * sh[0] * fz - sh[2] * fx, head.position.y + sh[1],
                                head.position.z + side * sh[0] * fx - sh[2] * fz };
        XrVector3f eye = VAdd(head.position, Rotate(o, { side * 0.032f, 0, 0 }));
        float look = Clamp01(VDot(Rotate(q, ahead), Rotate(o, ahead)));
        XrVector3f lb = { g_cfg.stockButt[0], g_cfg.stockButt[1], g_cfg.stockButt[2] };
        XrVector3f ls = { g_cfg.stockSight[0], g_cfg.stockSight[1], g_cfg.stockSight[2] };
        if (g_cfg.gunstock == 1 && g_ws.stock) {
            stock = 1;
            wShoulder = Smooth01((1.0f - VLen(VSub(VAdd(rear, Rotate(q, lb)), shoulder)) / 0.28f) * look);
            XrQuaternionf qa;
            if (wShoulder > 0.0f && QuatAim(VSub(lf, lb), VSub(front, shoulder), VNorm(VLerp(up0, up, wShoulder * 0.45f)), qa)) {
                // the butt at the shoulder, the front grip on the line from it to the front hand
                q = QuatSlerp(q, qa, wShoulder);
                at = VLerp(rear, VSub(shoulder, Rotate(qa, lb)), wShoulder);
            }
        } else if (g_cfg.gunstock == 2) {
            stock = 2;
            XrVector3f fwd = Rotate(q, ahead);
            wSight = Smooth01((1.0f - VLen(VSub(VAdd(rear, Rotate(q, ls)), eye)) / 0.30f) * look * look);
            if (!g_gp.damped) { g_gp.rear = rear; g_gp.front = front; g_gp.damped = true; }
            // the gun hand: along the barrel as it goes, sideways damped (more as the sights near the eye)
            XrVector3f d = VSub(rear, g_gp.rear);
            float along = VDot(d, fwd);
            float k = 1.0f - expf(-(45.0f + (8.0f - 45.0f) * wSight * 0.85f) * dt);
            g_gp.rear = VAdd(g_gp.rear, VAdd(VMul(fwd, along), VMul(VSub(d, VMul(fwd, along)), k)));
            g_gp.front = VLerp(g_gp.front, front, 1.0f - expf(-40.0f * dt));
            XrVector3f wu = VNorm(VLerp(up0, up, wSight * 0.35f));
            XrQuaternionf qd;
            if (QuatAim(lf, VSub(g_gp.front, g_gp.rear), wu, qd)) q = qd;
            at = g_gp.rear;
            // at the eye: the barrel along the line from the eye through the sights' line over the front hand (the
            // front grip may sit below and aside of it), the gun turned about the front hand
            XrVector3f ideal = VNorm(VSub(VAdd(g_gp.front, Rotate(q, { ls.x - lf.x, ls.y - lf.y, 0.0f })), eye));
            float c = VDot(Rotate(q, ahead), ideal);
            float cone = Clamp01(1.0f - acosf(c > 1.0f ? 1.0f : c < -1.0f ? -1.0f : c) * 57.29578f / 14.0f);
            float align = wSight * cone * 0.75f;
            XrQuaternionf qi, qh = q;
            if (align > 0.0f && QuatAim(ahead, ideal, wu, qi)) {
                q = QuatSlerp(q, qi, align);
                at = VAdd(g_gp.rear, VSub(Rotate(qh, lf), Rotate(q, lf)));   // (the front grip stays where it was)
            }
        }
    }
    if (stock != 2) g_gp.damped = false;
    // the smoothing: a slow turn filtered hard, a fast flick hardly (the place is not filtered)
    float level = g_cfg.weaponSmoothing;
    if (level > 0.0f && g_gp.filtered) {
        if (dt > 0.0f) {
            float n = Clamp01(level / 10.0f);
            float flick = Clamp01(QuatAngleDeg(g_gp.smooth, q) / dt / 120.0f);
            float lo = 35.0f + (4.0f - 35.0f) * n, hi = 90.0f + (35.0f - 90.0f) * n;
            g_gp.smooth = QuatSlerp(g_gp.smooth, q, 1.0f - expf(-(lo + (hi - lo) * flick) * dt));
        }
        q = g_gp.smooth;
    } else g_gp.smooth = q;
    g_gp.filtered = level > 0.0f;
    // Stage 4.1: Physical VR weapon recoil (spring-damped barrel kickback & muzzle climb; strongly damped two-handed)
    const float recScale = std::min(std::max(g_cfg.recoilScale, 0.0f), 2.5f);
    if (recScale > 0.01f && !VRRightEmpty()) {
        unsigned seq = g_shotRecoilSeq.load(std::memory_order_acquire);
        if (seq != g_gp.lastShotSeq) {
            bool kicked = (seq > g_gp.lastShotSeq) && (now - g_gp.lastKickAt >= 40);
            g_gp.lastShotSeq = seq;
            if (kicked) {
                g_gp.lastKickAt = now;
                const float wMul = g_shotRecoilMul.load(std::memory_order_relaxed);
                const float amp = recScale * wMul;
                const float pitchMul = xr.twoHand ? 0.38f : 1.0f;
                const float backMul  = xr.twoHand ? 0.55f : 1.0f;
                const float yawMul   = xr.twoHand ? 0.25f : 1.0f;
                g_gp.rng = g_gp.rng * 1664525u + 1013904223u;
                float rnd = ((float)((g_gp.rng >> 16) & 0xFFFF) / 32767.5f) - 1.0f;
                g_gp.recPitchVel += 1.15f * amp * pitchMul;
                g_gp.recBackVel  += 0.34f * amp * backMul;
                g_gp.recYawVel   += 0.22f * rnd * amp * yawMul;
                static int s_recLogN = 0;
                if (s_recLogN < 12) {
                    s_recLogN++;
                    Log("vr: physical recoil #%d (%s, amp=%.2f, pitchMul=%.2f)",
                        s_recLogN, xr.twoHand ? "2-hand" : "1-hand", amp, pitchMul);
                }
            }
        }
        if (dt > 0.0f && (fabsf(g_gp.recPitch) + fabsf(g_gp.recPitchVel) + fabsf(g_gp.recBack) + fabsf(g_gp.recBackVel) > 1e-4f)) {
            const float omega = xr.twoHand ? 26.0f : 18.0f;
            const float damp  = 2.0f * 0.84f * omega;
            const float hdt   = std::min(dt, 0.04f);
            g_gp.recPitchVel += (-omega * omega * g_gp.recPitch - damp * g_gp.recPitchVel) * hdt;
            g_gp.recPitch = std::min(std::max(g_gp.recPitch + g_gp.recPitchVel * hdt, -0.05f), 0.24f);
            g_gp.recBackVel  += (-omega * omega * g_gp.recBack  - damp * g_gp.recBackVel) * hdt;
            g_gp.recBack  = std::min(std::max(g_gp.recBack  + g_gp.recBackVel  * hdt, -0.008f), 0.045f);
            g_gp.recYawVel   += (-omega * omega * g_gp.recYaw   - damp * g_gp.recYawVel) * hdt;
            g_gp.recYaw   = std::min(std::max(g_gp.recYaw   + g_gp.recYawVel   * hdt, -0.06f), 0.06f);
            XrQuaternionf qP = { sinf(g_gp.recPitch * 0.5f), 0.0f, 0.0f, cosf(g_gp.recPitch * 0.5f) };
            XrQuaternionf qY = { 0.0f, sinf(g_gp.recYaw * 0.5f), 0.0f, cosf(g_gp.recYaw * 0.5f) };
            q = QuatMul(q, QuatMul(qY, qP));
            XrVector3f kb = Rotate(q, { 0.0f, 0.0f, g_gp.recBack });
            at = VAdd(at, kb);
        }
    } else {
        g_gp.recPitch = g_gp.recPitchVel = g_gp.recBack = g_gp.recBackVel = g_gp.recYaw = g_gp.recYawVel = 0.0f;
    }
    XrVector3f move = VSub(at, grip);
    {
        std::lock_guard<std::mutex> lk(g_gp.mx);
        g_gp.on = true;
        g_gp.rot = QuatMul(q, QuatConj(q0));
        g_gp.move = move;
    }
    if (g_cfg.logFps && xr.twoHand && now - g_gp.logAt > 1000) {
        g_gp.logAt = now;
        XrVector3f f = Rotate(q, ahead);
        Log("vr: gun pose: stock %d shoulder %.2f sight %.2f, %.1f deg from the plain hold, grip moved %.3f m, aim (%.3f %.3f %.3f)",
            stock, wShoulder, wSight, QuatAngleDeg(q, plain), VLen(move), f.x, f.y, f.z);
    }
}

static void UpdateGestures(XINPUT_GAMEPAD& p, DWORD now)
{
    XrTime t = g_lastDisplayTime.load();
    if (!t) return;
    float speed[2] = {};
    XrVector3f velocity[2] = {};
    for (int h = 0; h < 2; h++) {
        XrSpaceVelocity vel = { XR_TYPE_SPACE_VELOCITY };
        XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION, &vel };
        if (xr.gripSpace[h] && XR_SUCCEEDED(xrLocateSpace(xr.gripSpace[h], xr.localSpace, t, &loc))) {
            g_gripPos[h] = { loc.pose.position.x, loc.pose.position.y, loc.pose.position.z };
            if (vel.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT)
                velocity[h] = vel.linearVelocity,
                speed[h] =sqrtf(vel.linearVelocity.x * vel.linearVelocity.x + vel.linearVelocity.y * vel.linearVelocity.y +
                                 vel.linearVelocity.z * vel.linearVelocity.z);
            g_handSpeed[h] = speed[h];
        }
        XrPosef a;
        XrVector3f rg;
        if (h == GunIdx() ? LocateRightAim(t, a, &rg) : LocateHand(xr.aimSpace[h], t, a)) {
            const XrQuaternionf& o = a.orientation;
            g_aimPos[h] = { a.position.x, a.position.y, a.position.z };
            g_aimFwd[h] = { -2 * (o.x * o.z + o.y * o.w), -2 * (o.y * o.z - o.x * o.w), -(1 - 2 * (o.x * o.x + o.y * o.y)) };
            if (h == GunIdx()) g_gripPos[h] = { rg.x, rg.y, rg.z };
        }
    }
    auto dist = [](Vec3f a, Vec3f b) { return sqrtf((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z)); };

    // two-handed hold: the other hand's grip squeezed at the held weapon's front grip (from its model), kept until
    // released. The hand holding the gun (G) leads - right or left; the other one (S) only points the barrel.
    const int G = GunIdx(), S = 1 - G;
    float leftSqueeze = GetFloat(xr.grip[0]);
    float squeeze[2] = { leftSqueeze, GetFloat(xr.grip[1]) };
    Vec3f fore = { g_aimPos[G].x + g_aimFwd[G].x * g_cfg.twoHandReach, g_aimPos[G].y + g_aimFwd[G].y * g_cfg.twoHandReach,
                   g_aimPos[G].z + g_aimFwd[G].z * g_cfg.twoHandReach };
    float fg[3];
    XrPosef gunAim;
    if (IKForegrip(fg) && LocateRightAim(t, gunAim, nullptr)) {
        // relative to where the gun hand holds the controller, in the aim axes
        XrVector3f w = Rotate(gunAim.orientation, { fg[0], fg[1], fg[2] });
        fore = { g_gripPos[G].x + w.x, g_gripPos[G].y + w.y, g_gripPos[G].z + w.z };
    }
    g_forePos = fore;
    if (g_setup.active) { xr.twoHand = false; GunPoseOff(); return; }   // (the grips move the setup's cubes now)
    bool turretGrips = UpdateTurretGrips(squeeze);
    if (turretGrips || !g_cfg.twoHanded || WeaponsMeleeHeld() >= 0 || VRGunHand() < 0) xr.twoHand = false;   // (both hands free for it)
    else if (xr.twoHand) xr.twoHand = squeeze[S] > 0.35f;
    else if (squeeze[S] > 0.6f && !xr.gripHeld[S] && dist(g_gripPos[S], fore) < g_cfg.twoHandRadius) {
        xr.twoHand = true;
        VRHaptic(S, 0.4f, 0.05f);
        Log("vr: two-handed hold (gun in the %s hand)", G ? "right" : "left");
    }
    // Grenade grab: strictly from the left-wrist item/grenade dock (belt pouch removed).
    const int wristHovH = g_wristDockHoverHand.load(std::memory_order_relaxed);
    for (int h = 0; h < 2 && g_cfg.grenadeGrab && !xr.grenade && !IKPawnIsVehicle() && !turretGrips; h++) {
        if (wristHovH != h) continue;
        bool free = !xr.twoHand && WeaponsMeleeHeld() != h;
        if (!free || squeeze[h] <= 0.6f || xr.gripHeld[h]) continue;
        if (h == GunIdx())
            g_wristEmptyRight.store(true, std::memory_order_relaxed);
        xr.grenade = true;
        xr.grenadeHand = h;
        xr.grenadeArmed = false;
        GrenadeGrab(h);
        g_wristGrabFlashAt.store(now, std::memory_order_relaxed);
        VRSound(kSndTake);
        VRHaptic(h, 0.70f, 0.050f);
        VRHaptic(1 - h, 0.40f, 0.030f);
        Log("vr: wrist dock grip-grab -> grenade in hand %d", h);
    }
    if (xr.grenade || GrenadeHeld()) xr.grenadeAt = now;
    if (xr.grenade) {
        int h = xr.grenadeHand;
        if (!xr.grenadeArmed && GetFloat(xr.trigger[h]) > 0.6f) {
            xr.grenadeArmed = true;
            GrenadeArm();
            VRHaptic(h, 0.8f, 0.1f);
        }
        if (squeeze[h] < 0.35f) {
            xr.grenade = false;
            GrenadeRelease();
        }
        if (h == GunIdx()) p.bRightTrigger = 0;   // (the trigger arms the grenade: not a shot or the game's fine aim now)
        else p.bLeftTrigger = 0;
    }
    // pointing at a pickup with a free hand: a new squeeze pulls it (skip while hovering left-wrist dock)
    for (int h = 0; h < 2; h++) {
        if (squeeze[h] > 0.6f && !xr.gripHeld[h] && g_tg.held[h] < 0 && !(xr.grenade && xr.grenadeHand == h) &&
            wristHovH != h && PullGrab(h))
            xr.pullSqueeze[h] = true;
        if (squeeze[h] < 0.35f) xr.pullSqueeze[h] = false;
    }
    if (PullWantInteract()) p.wButtons |= XINPUT_GAMEPAD_X;   // a pulled weapon: "hold X" takes it
    // the use button (X) on the grip: a new squeeze of a free hand not on the wrist dock
    for (int h = 0; h < 2; h++) {
        bool busy = (xr.twoHand && h == S) || (xr.grenade && xr.grenadeHand == h) || xr.pullSqueeze[h] ||
                    (wristHovH == h) ||
                    (h == G && VRGunHand() >= 0) || WeaponsMeleeHeld() == h || IKPawnIsVehicle() ||
                    WeaponsOnTurret();   // (the hands hold the turret's handles: getting off is the wheel's empty hand)
        if (g_cfg.gripUse && !busy && squeeze[h] > 0.6f && !xr.gripHeld[h]) {
            xr.use[h] = true;
            VRHaptic(h, 0.2f, 0.02f);
        }
        if (squeeze[h] < 0.35f || busy || !g_cfg.gripUse) xr.use[h] = false;
        if (xr.use[h]) p.wButtons |= XINPUT_GAMEPAD_X;
    }
    for (int h = 0; h < 2; h++) xr.gripHeld[h] = squeeze[h] > 0.6f || (xr.gripHeld[h] && squeeze[h] > 0.35f);   // grab only on a new squeeze
    xr.leftGripHeld = xr.gripHeld[0];
    if (VRGunHand() < 0 && !IKPawnIsVehicle()) p.bRightTrigger = 0;   // the gun put away: nothing to fire (never block vehicles!)
    if (g_tg.held[0] >= 0 || g_tg.held[1] >= 0)   // on a turret's grips: the gun hand's trigger fires, the other aims (LT kept)
        p.bRightTrigger = (BYTE)(GetFloat(xr.trigger[G]) * 255.0f);
    {
        static bool s_detTrigWas = false;
        const bool canDet = !IKPawnIsVehicle() && !g_setup.active && !xr.grenade && !GrenadeHeld();
        bool trigDown = canDet && (GetFloat(xr.trigger[S]) > 0.55f);
        if (trigDown && !s_detTrigWas) WeaponsRequestDetonate();
        s_detTrigWas = trigDown;
    }
    UpdateGunPose(t, G, S, fore, now);   // held with both hands: turned onto the front hand, the virtual stock; smoothed
    if (xr.twoHand && g_cfg.gripAbilities) p.wButtons &= ~(S == 0 ? XINPUT_GAMEPAD_LEFT_SHOULDER : XINPUT_GAMEPAD_RIGHT_SHOULDER);

    // ability buttons (bumpers): pressed now
    WORD bumpers = p.wButtons & (XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER);
    if (bumpers & ~xr.prevButtons) g_abilityAt = now;
    if (g_cfg.logFps && (bumpers ^ xr.prevButtons) & (XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER))
        Log("vr: abilities LB %d RB %d", !!(bumpers & XINPUT_GAMEPAD_LEFT_SHOULDER), !!(bumpers & XINPUT_GAMEPAD_RIGHT_SHOULDER));
    xr.prevButtons = p.wButtons;

    // aiming without the zoom button: weapon held with both hands and raised to the ready position (in front of the
    // face, pointing where you look); the raised weapon also shows a sniper scope
    xr.raised = false;
    XrPosef head = {};
    const bool haveHead = (xr.viewSpace && LocateHand(xr.viewSpace, t, head));
    if (haveHead) {
        const XrQuaternionf& o = head.orientation;
        Vec3f hf = { -2 * (o.x * o.z + o.y * o.w), -2 * (o.y * o.z - o.x * o.w), -(1 - 2 * (o.x * o.x + o.y * o.y)) };
        Vec3f hp = { head.position.x, head.position.y, head.position.z };
        Vec3f wf = g_aimFwd[G];
        if (xr.twoHand) {   // the barrel runs from the gun hand to the other one
            Vec3f d = { g_gripPos[S].x - g_gripPos[G].x, g_gripPos[S].y - g_gripPos[G].y, g_gripPos[S].z - g_gripPos[G].z };
            float l = sqrtf(d.x * d.x + d.y * d.y + d.z * d.z);
            if (l > 0.05f) wf = { d.x / l, d.y / l, d.z / l };
        }
        float along = wf.x * hf.x + wf.y * hf.y + wf.z * hf.z;
        float below = hp.y - g_aimPos[G].y;
        xr.raised = dist(g_aimPos[G], hp) < 0.45f && below < 0.30f && along > 0.8f;

        // grenade: a throw with the free left hand (fast, forward where you look) = the game's grenade button (B)
        const XrVector3f& lv = velocity[0];
        if (g_cfg.throwGesture && !g_cfg.grenadeGrab && !xr.twoHand && WeaponsMeleeHeld() != 0 && !WheelIsOpen() && now - xr.throwAt > 1000 &&
            speed[0] > g_cfg.throwSpeed && (lv.x * hf.x + lv.y * hf.y + lv.z * hf.z) / speed[0] > 0.6f) {
            xr.throwAt = now;
            xr.throwPulse = 10;
            g_meleeDir[0] = lv.x;   // thrown where the hand moved (as a melee swing aims)
            g_meleeDir[1] = lv.z;
            xr.meleeAt = now;
            VRHaptic(0, 0.7f, 0.06f);
            Log("vr: grenade throw (%.1f m/s)", speed[0]);
        }
    }
    // (the left trigger is also some weapons' second action, so this only adds to it)
    if (g_cfg.physicalAim && !IKPawnIsVehicle() && xr.twoHand && xr.raised) p.bLeftTrigger = 255;

    // Physical contact melee: requires deliberate arm swing (speed >= MeleeSpeed, >= 0.22 m arc, sustained velocity, vanilla ~950 ms cadence)
    struct SwingSample { DWORD at; Vec3f relPos; float speed; };
    static SwingSample s_swingRing[2][16] = {};
    static int s_swingHead[2] = {};
    static int s_swingCount[2] = {};
    if (haveHead) {
        for (int h = 0; h < 2; ++h) {
            Vec3f relP = { g_gripPos[h].x - head.position.x, g_gripPos[h].y - head.position.y, g_gripPos[h].z - head.position.z };
            s_swingRing[h][s_swingHead[h]] = { now, relP, speed[h] };
            s_swingHead[h] = (s_swingHead[h] + 1) % 16;
            if (s_swingCount[h] < 16) ++s_swingCount[h];
        }
    } else {
        s_swingCount[0] = s_swingCount[1] = 0;
    }

    bool grenadeNow = xr.grenade || GrenadeHeld() || now - xr.grenadeAt < 1000;
    if (g_cfg.meleeGesture && !grenadeNow && !WheelIsOpen() && !IKPawnIsVehicle() && !WeaponsOnTurret()) {
        const float minSpeed = fmaxf(g_cfg.meleeSpeed, 1.8f);
        for (int h = 0; h < 2; h++) {
            bool busy = (xr.twoHand && h == S) || (xr.grenade && xr.grenadeHand == h) || g_tg.held[h] >= 0 || PullHoldingProp(h);
            if (busy) continue;
            bool swinging = false;
            if (haveHead && speed[h] >= minSpeed && s_swingCount[h] >= 2) {
                Vec3f curRel = { g_gripPos[h].x - head.position.x, g_gripPos[h].y - head.position.y, g_gripPos[h].z - head.position.z };
                float maxDisp = 0.0f;
                Vec3f maxDispVec = {};
                int fastFrames = 0;
                for (int si = 0; si < s_swingCount[h]; ++si) {
                    const SwingSample& sm = s_swingRing[h][si];
                    const DWORD age = now - sm.at;
                    if (age <= 170u) {
                        Vec3f dv = { curRel.x - sm.relPos.x, curRel.y - sm.relPos.y, curRel.z - sm.relPos.z };
                        float d = sqrtf(dv.x * dv.x + dv.y * dv.y + dv.z * dv.z);
                        if (d > maxDisp) { maxDisp = d; maxDispVec = dv; }
                    }
                    if (age <= 80u && sm.speed >= minSpeed * 0.55f) ++fastFrames;
                }
                float alignDot = 0.0f;
                if (maxDisp > 0.05f && speed[h] > 0.1f) {
                    alignDot = (velocity[h].x * maxDispVec.x + velocity[h].y * maxDispVec.y + velocity[h].z * maxDispVec.z)
                               / (speed[h] * maxDisp);
                }
                swinging = (maxDisp >= 0.22f) && (fastFrames >= 2) && (alignDot > 0.30f);
                if (g_cfg.logFps) {
                    static DWORD s_swLogAt[2] = {};
                    if (swinging || now - s_swLogAt[h] >= 250u) {
                        s_swLogAt[h] = now;
                        Log("vr: melee swing probe h=%d spd=%.2f disp=%.3f fast=%d dot=%.2f -> sw=%d",
                            h, speed[h], maxDisp, fastFrames, alignDot, swinging ? 1 : 0);
                    }
                }
            }
            if (MeleeContact(h, swinging, now) && now - xr.meleeAt >= 950) {
                xr.meleeAt = now;
                xr.meleePulse = 10;
                g_meleeDir[0] = velocity[h].x;
                g_meleeDir[1] = velocity[h].z;
                VRHaptic(h, 0.90f, 0.085f);
                Log("vr: contact melee client fallback (%s hand, %.1f m/s)", h ? "right" : "left", speed[h]);
            }
        }
    }
    if (GrenadeWantPress()) xr.throwPulse = 10;
    if (xr.throwPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_B; xr.throwPulse--; }
    if (xr.meleePulse == 10) WeaponsStrike(1);
    if (xr.meleePulse > 0) { p.wButtons |= XINPUT_GAMEPAD_RIGHT_THUMB; xr.meleePulse--; }
}

static std::atomic<float> g_crouchStickAxis{ 0.0f };
static std::atomic<float> g_bonelabSprint01{ 0.0f };
static std::atomic<bool>  g_combatSlow{ false };
static std::atomic<bool>  g_climbGrip[2] = { false, false };
static std::atomic<bool>  g_anyGripHeld[2] = { false, false };
static std::atomic<float> g_leftStickX{ 0.0f };
static std::atomic<float> g_leftStickY{ 0.0f };
static std::atomic<bool>  g_sprinting{ false };
static std::atomic<DWORD> g_boostSteeringAt{ 0 };
static std::atomic<bool>  g_vehLeftSteerActive{ false };
static std::atomic<bool>  g_rightTrigHeld{ false };
static std::atomic<bool>  g_wristVisible{ false };

static bool WheelIsOpen();

float VRCrouchStickAxis() { return g_crouchStickAxis.load(std::memory_order_relaxed); }
float VRBonelabSprint01() { return g_bonelabSprint01.load(std::memory_order_relaxed); }
bool  VRCombatSlow()      { return g_combatSlow.load(std::memory_order_relaxed); }
bool  VRClimbGripHeld(int h) { return (h == 0 || h == 1) && g_climbGrip[h].load(std::memory_order_relaxed); }
bool  VRAnyGripHeld(int h)   { return (h == 0 || h == 1) && g_anyGripHeld[h].load(std::memory_order_relaxed); }
void  VRGetLeftStick(float& x, float& y) { x = g_leftStickX.load(std::memory_order_relaxed); y = g_leftStickY.load(std::memory_order_relaxed); }
bool  VRIsSprinting()     { return g_sprinting.load(std::memory_order_relaxed); }
bool  VRVehicleBoostSteering()   { DWORD at = g_boostSteeringAt.load(std::memory_order_relaxed); return at && GetTickCount() - at < 250; }
bool  VRVehicleLeftSteerActive() { return g_vehLeftSteerActive.load(std::memory_order_relaxed); }
bool  VRRightTriggerHeld()       { return g_rightTrigHeld.load(std::memory_order_relaxed); }
bool  VRWristWatchActive()       { return g_wristVisible.load(std::memory_order_relaxed); }

// Stage 4.5: Transform gesture — squeeze both grips together in front of chest (<0.35 m apart) then spread
// apart (>=0.35 m spread to >0.6 m apart within 0.4 s) -> pulses LS transform (1.5 s cooldown).
static bool TransformGesture(bool down0, bool down1)
{
    static struct { DWORD at; float side[2]; bool chest; } ring[64];
    static int n = 0, headIdx = 0;
    static DWORD firedAt = 0;
    static bool fired = false, chestLatched = false;
    if (!g_cfg.transformGesture || !down0 || !down1) { n = 0; fired = false; chestLatched = false; return false; }
    if (fired) return false;
    DWORD now = GetTickCount();
    XrTime t = g_lastDisplayTime.load();
    XrPosef head, g[2];
    if (!t || !xr.viewSpace || !LocateHand(xr.viewSpace, t, head) || !xr.gripSpace[0] || !xr.gripSpace[1] ||
        !LocateHand(xr.gripSpace[0], t, g[0]) || !LocateHand(xr.gripSpace[1], t, g[1])) {
        n = 0;
        return false;
    }
    auto& s = ring[headIdx];
    s.at = now;
    float sx = g[1].position.x - g[0].position.x, sy = g[1].position.y - g[0].position.y, sz = g[1].position.z - g[0].position.z;
    s.chest = sx * sx + sy * sy + sz * sz < 0.35f * 0.35f;
    XrVector3f lateral = Rotate(head.orientation, { 1.0f, 0.0f, 0.0f });
    float flat = sqrtf(lateral.x * lateral.x + lateral.z * lateral.z);
    if (flat < 0.1f) { n = 0; return false; }
    for (int h = 0; h < 2; h++) {
        float dx = g[h].position.x - head.position.x, dz = g[h].position.z - head.position.z;
        float drop = head.position.y - g[h].position.y;
        s.side[h] = (dx * lateral.x + dz * lateral.z) / flat;
        float forward = (dx * lateral.z - dz * lateral.x) / flat;
        s.chest = s.chest && drop > 0.1f && drop < 0.6f && forward > 0.1f && dx * dx + dz * dz < 0.6f * 0.6f;
    }
    if (s.chest && !chestLatched && now - firedAt >= 1500) {
        chestLatched = true;
        VRHaptic(0, 0.22f, 0.025f);
        VRHaptic(1, 0.22f, 0.025f);
    }
    int cur = headIdx;
    headIdx = (headIdx + 1) % 64;
    if (n < 64) n++;
    if (now - firedAt < 1500) return false;
    for (int i = 1; i < n; i++) {
        const auto& o = ring[(cur - i + 64) % 64];
        if (now - o.at > 400) break;
        float left = o.side[0] - s.side[0], right = s.side[1] - o.side[1];
        if (o.chest && left > 0.10f && right > 0.10f && left + right > 0.35f && s.side[1] - s.side[0] > 0.6f) {
            firedAt = now;
            fired = true;
            n = 0;
            VRHaptic(0, 0.60f, 0.08f);
            VRHaptic(1, 0.60f, 0.08f);
            Log("vr: transform gesture (hands spread %.2f m in %u ms) -> transform", left + right, (unsigned)(now - o.at));
            return true;
        }
    }
    return false;
}

static void UpdateWeaponWheel(XINPUT_GAMEPAD& p, const float grip[2], DWORD now);

static void UpdateTransformHaptics(bool gameplay, DWORD now)
{
    static bool  s_wasActive = false;
    static bool  s_lockFired = false;
    static DWORD s_lastServoAt = 0;
    static int   s_servoSide = 0;
    if (!gameplay || g_cfg.transformMode <= 0 || !CameraPlayerView()) {
        s_wasActive = false;
        s_lockFired = false;
        return;
    }
    bool act = false, toVeh = false;
    float prog = 0.0f;
    CameraTransformState(act, prog, toVeh);
    prog = std::min(std::max(prog, 0.0f), 1.0f);
    if (act && !s_wasActive) {
        s_wasActive = true;
        s_lockFired = false;
        s_lastServoAt = now;
        s_servoSide = 0;
        VRHaptic(0, 0.45f, 0.035f);
        VRHaptic(1, 0.45f, 0.035f);
        Log("vr: transform haptics start (mode=%d, toVeh=%d)", g_cfg.transformMode, toVeh ? 1 : 0);
    } else if (act) {
        if (prog >= 0.12f && prog <= 0.80f && now - s_lastServoAt >= 90) {
            s_lastServoAt = now;
            s_servoSide ^= 1;
            const float bell = sinf(prog * 3.14159265f);
            VRHaptic(s_servoSide, std::min(0.18f + 0.20f * bell, 0.90f), 0.025f);
        }
        if (prog >= 0.82f && !s_lockFired) {
            s_lockFired = true;
            VRHaptic(0, 0.68f, 0.075f);
            VRHaptic(1, 0.68f, 0.075f);
        }
    } else if (s_wasActive) {
        if (!s_lockFired) {
            VRHaptic(0, 0.68f, 0.075f);
            VRHaptic(1, 0.68f, 0.075f);
        }
        s_wasActive = false;
        s_lockFired = false;
    }
}

static std::atomic<bool> g_ctrlProfileQueried{ false };
static void DetectActiveController();

static void UpdateInput()
{
    if (!xr.running || !xr.actionSet) return;
    XrActiveActionSet as = { xr.actionSet, XR_NULL_PATH };
    XrActionsSyncInfo si = { XR_TYPE_ACTIONS_SYNC_INFO };
    si.countActiveActionSets = 1;
    si.activeActionSets = &as;
    if (XR_FAILED(xrSyncActions(xr.session, &si))) return;
    if (!g_ctrlProfileQueried.load(std::memory_order_relaxed)) DetectActiveController();

    UpdateFingers();
    XINPUT_GAMEPAD p = {};
    XrVector2f ls = GetStick(xr.stick[0]), rs = GetStick(xr.stick[1]);
    StickToShorts(ls, p.sThumbLX, p.sThumbLY);
    StickToShorts(rs, p.sThumbRX, p.sThumbRY);
    if (g_cfg.logFps) {
        float r = sqrtf(ls.x * ls.x + ls.y * ls.y);
        static DWORD lastStickLog;
        DWORD tNow = GetTickCount();
        if (r > 0.05f && tNow - lastStickLog >= 250) {
            lastStickLog = tNow;
            Log("vr: L-stick raw (%.3f, %.3f) r=%.3f -> out (%d, %d) [dz=%.2f outer=%.2f]",
                ls.x, ls.y, r, (int)p.sThumbLX, (int)p.sThumbLY, g_cfg.stickDeadzone, g_cfg.stickOuterDeadzone);
        }
    }
    // the gun hand's trigger fires (RT), the other one is the game's fine aim / second action (LT)
    p.bLeftTrigger = (BYTE)(GetFloat(xr.trigger[GunIdx() ^ 1]) * 255.0f);
    p.bRightTrigger = (BYTE)(GetFloat(xr.trigger[GunIdx()]) * 255.0f);
    if (GetBool(xr.btn[kA])) p.wButtons |= XINPUT_GAMEPAD_A;
    bool gameplay = CameraInGameplay();
    // Stage 5.5: skippable Bink video (logos / story FMVs) -> hold any face button (A/B/X/Y) for [Input] SkipHold s
    bool movieSkippable = GameMoviePlaying();
    if (movieSkippable) gameplay = false;
    {
        static DWORD s_skipAt = 0;
        static bool  s_skipDone = false;
        bool face = GetBool(xr.btn[kA]) || GetBool(xr.btn[kB]) || GetBool(xr.btn[kX]) || GetBool(xr.btn[kY]);
        if (!movieSkippable || !face) {
            s_skipAt = 0;
            s_skipDone = false;
        } else {
            DWORD tNowSkip = GetTickCount();
            if (!s_skipAt) s_skipAt = tNowSkip ? tNowSkip : 1;
            DWORD holdMs = (DWORD)(std::max(g_cfg.skipHold, 0.0f) * 1000.0f);
            if (!s_skipDone && tNowSkip - s_skipAt >= holdMs) {
                s_skipDone = true;
                GameMovieSkip();
                VRSound(kSndBack);
                VRHaptic(0, 0.50f, 0.08f);
                VRHaptic(1, 0.50f, 0.08f);
            }
        }
    }
    if (GetBool(xr.btn[kB]) && (!gameplay || g_cfg.gripAbilities)) p.wButtons |= XINPUT_GAMEPAD_B;   // (VR layout: below)
    if (GetBool(xr.btn[kX])) p.wButtons |= XINPUT_GAMEPAD_X;
    float grip[2] = { GetFloat(xr.grip[0]), GetFloat(xr.grip[1]) };
    DWORD now = GetTickCount();
    if (!gameplay || g_cfg.gripAbilities) {
        // menus (tabs) and the old layout: grips = bumpers, Y = next weapon
        if (grip[0] > 0.6f) p.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
        if (grip[1] > 0.6f) p.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
        if (GetBool(xr.btn[kY])) p.wButtons |= XINPUT_GAMEPAD_Y;
        if (GetBool(xr.btn[kLClick])) p.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
        if (GetBool(xr.btn[kRClick])) p.wButtons |= XINPUT_GAMEPAD_RIGHT_THUMB;
    } else {
        // VR layout: the grips hold things (the weapon's front, grenades, pickups); the left trigger stays the game's
        // (fine aim / the weapon's second action, e.g. detonating grenades; vehicle boost). A = jump, X = the game's X
        // (reload, use), the right click = second ability (LB) for as long as it is down. B tapped = main ability (RB),
        // held = the weapon wheel (UpdateWeaponWheel). Y = the game's B (the grenade throw). The right stick turns
        // sideways; flicked up = the previous weapon, down = the next one (its vertical axis is not the game's: the
        // head looks up and down). The left click = transform (LS, one press). Grenades also from the belt with a
        // grip. Melee: a punch forward with a hand.
        UpdateWeaponWheel(p, grip, now);   // (takes up B and the right stick's direction)
        if (xr.stickDir) p.sThumbRX = 0;   // (held up or down: no turning meanwhile)
        p.sThumbRY = 0;
        if (xr.bPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER; xr.bPulse--; }
        if (xr.lbPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER; xr.lbPulse--; }
        if (GetBool(xr.btn[kY])) p.wButtons |= XINPUT_GAMEPAD_B;
        if (GetBool(xr.btn[kRClick])) p.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
        if (GetBool(xr.btn[kLClick])) p.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
        if (xr.exitPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_X; xr.exitPulse--; }
    }

    // ---- Stage 3: Boneworks/Bonelab crouch stick, arm-swing sprint & climb grips ----
    {
        const bool isBossDest = IKIsDestroyer() || BossModeLocalIsBoss();
        const bool vehicleNow = IKPawnIsVehicle();
        const bool tankNow = vehicleNow && (IKVehicleIsTank() || isBossDest);
        const bool onTurretNow = WeaponsOnTurret();
        const bool robotPlay = gameplay && !g_setup.active && !WheelIsOpen() && !vehicleNow && !onTurretNow;
        if (isBossDest && vehicleNow && gameplay && !g_setup.active && !WheelIsOpen()) {
            p.bLeftTrigger = 0;
            p.wButtons &= ~XINPUT_GAMEPAD_A;   // Destroyer Tank has no boost or hover-jump thruster
        }
        g_rightTrigHeld.store(gameplay && !g_setup.active && p.bRightTrigger > 40, std::memory_order_relaxed);
        const bool boostNow = gameplay && vehicleNow && !tankNow && !g_setup.active && g_cfg.vehicleLeftSteer != 0 &&
                              (p.bLeftTrigger > 30);
        g_vehLeftSteerActive.store(boostNow, std::memory_order_relaxed);
        g_boostSteeringAt.store(boostNow ? now : 0, std::memory_order_relaxed);
        g_leftStickX.store(gameplay && !g_setup.active ? ls.x : 0.0f, std::memory_order_relaxed);
        g_leftStickY.store(gameplay && !g_setup.active ? ls.y : 0.0f, std::memory_order_relaxed);

        // Right-stick vertical virtual crouch (enabled for all characters including seated VR & Destroyer)
        float crouchAxis = 0.0f;
        if (robotPlay && g_cfg.stickCrouch && !g_cfg.gripAbilities) {
            float ay = fabsf(rs.y), ax = fabsf(rs.x);
            if (ay > 0.28f && ay > ax * 1.15f) {
                float mag = (ay - 0.28f) / 0.72f;
                crouchAxis = rs.y > 0.0f ? mag : -mag;
                p.sThumbRX = 0;   // keep vertical crouch from triggering yaw turn
            }
        }
        g_crouchStickAxis.store(crouchAxis, std::memory_order_relaxed);

        // Flying jets/planes: right stick up/down controls Ascend (A) / Descend (B), keeping yaw steady
        if (gameplay && !g_setup.active && !WheelIsOpen() && !g_cfg.gripAbilities && vehicleNow && IKVehicleIsJet()) {
            float ay = fabsf(rs.y), ax = fabsf(rs.x);
            if (ay > 0.32f && ay > ax * 1.10f) {
                if (rs.y > 0.0f) p.wButtons |= XINPUT_GAMEPAD_A;
                else             p.wButtons |= XINPUT_GAMEPAD_B;
                p.sThumbRX = 0;
            }
        }

        // Combat slowdown flag (aiming or firing in robot form)
        const bool adsHeld = robotPlay && (p.bLeftTrigger > 90);
        const bool fireHeld = robotPlay && (p.bRightTrigger > 45);
        g_combatSlow.store(adsHeld || fireHeld, std::memory_order_relaxed);

        // Climbing grips (both hands when free — left off-hand when not two-handing/grenading/holding prop, or when hand touches wall)
        const bool grip0Down = grip[0] > 0.6f;
        const bool grip1Down = grip[1] > 0.6f;
        g_anyGripHeld[0].store(gameplay && !g_setup.active && !WheelIsOpen() && grip0Down, std::memory_order_relaxed);
        g_anyGripHeld[1].store(gameplay && !g_setup.active && !WheelIsOpen() && grip1Down, std::memory_order_relaxed);
        const bool canClimb = robotPlay && !isBossDest && g_cfg.physLocomotion && g_cfg.physClimb > 0 && !g_cfg.gripAbilities;
        const int wristHovNow = g_wristDockHoverHand.load(std::memory_order_relaxed);
        float climbWallN[3] = {}, climbPressM = 0.0f;
        const bool leftWallTouch = canClimb && CameraHandWallContact(0, climbWallN, climbPressM);
        g_climbGrip[0].store(canClimb && grip0Down && wristHovNow != 0 && (!VRTwoHanded() || leftWallTouch) && GrenadeHand() != 0 && !PullHoldingProp(0), std::memory_order_relaxed);
        g_climbGrip[1].store(canClimb && grip1Down && wristHovNow != 1 && !VRRightTriggerHeld() && GrenadeHand() != 1 && !PullHoldingProp(1), std::memory_order_relaxed);
        if (CameraIsClimbing()) p.wButtons &= ~XINPUT_GAMEPAD_X;   // don't hijack X use while climbing

        // Stage 4.5: Transform gesture (squeeze both grips at chest & spread hands apart -> pulses LS; LS click still works!)
        static int s_transformPulse = 0;
        if (gameplay && !g_setup.active && !WheelIsOpen() && !onTurretNow && !CameraIsClimbing() && !g_cfg.gripAbilities &&
            TransformGesture(grip0Down, grip1Down)) {
            s_transformPulse = 8;
        }
        if (s_transformPulse > 0) {
            p.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
            s_transformPulse--;
        }

        // Bonelab progressive sprint: double-flick forward OR hold full forward 0.45 s OR natural arm-swing pump
        static DWORD s_spTick = 0, s_fwdFullSince = 0, s_flickAt = 0;
        static int   s_flickStage = 0;
        static bool  s_runLatched = false, s_prevHandOk = false;
        static float s_sprintVal = 0.0f, s_prevHandY[2] = {};
        const float dtS = s_spTick ? std::min((float)(now - s_spTick) * 0.001f, 0.1f) : 0.016f;
        s_spTick = now;

        const bool canRun = robotPlay && !isBossDest && g_cfg.physLocomotion && g_cfg.bonelabSprint &&
                            !CameraIsClimbing() && !adsHeld && !fireHeld;
        if (canRun) {
            const float mag = sqrtf(ls.x * ls.x + ls.y * ls.y);
            const bool fwdFull = (ls.y >= 0.74f && mag >= 0.84f);
            if (s_flickStage == 0) {
                if (ls.y > 0.78f) { s_flickStage = 1; s_flickAt = now; }
            } else if (s_flickStage == 1) {
                if (now - s_flickAt > 380) s_flickStage = 0;
                else if (ls.y < 0.44f) { s_flickStage = 2; s_flickAt = now; }
            } else if (s_flickStage == 2) {
                if (now - s_flickAt > 380) s_flickStage = 0;
                else if (ls.y > 0.78f) {
                    s_flickStage = 0;
                    if (!s_runLatched) VRHaptic(0, 0.16f, 0.02f);
                    s_runLatched = true;
                }
            }
            if (fwdFull) {
                if (!s_fwdFullSince) s_fwdFullSince = now;
                if (now - s_fwdFullSince >= 450) s_runLatched = true;
            } else {
                s_fwdFullSince = 0;
            }
            // Natural-Locomotion arm-swing pump while pushing stick forward
            XrTime dispT = g_lastDisplayTime.load();
            if (ls.y > 0.55f && !s_runLatched && xr.aimSpace[0] && xr.aimSpace[1] && dispT) {
                XrPosef p0 = {}, p1 = {};
                if (LocateHand(xr.aimSpace[0], dispT, p0) && LocateHand(xr.aimSpace[1], dispT, p1)) {
                    if (s_prevHandOk && dtS > 0.004f) {
                        float dy0 = p0.position.y - s_prevHandY[0], dy1 = p1.position.y - s_prevHandY[1];
                        float vy0 = fabsf(dy0) / dtS, vy1 = fabsf(dy1) / dtS;
                        if (vy0 > 0.95f && vy0 < 4.5f && (dy0 * dy1 < 0.0f || vy1 > 0.65f)) {
                            s_runLatched = true;
                            VRHaptic(0, 0.14f, 0.018f);
                        }
                    }
                    s_prevHandY[0] = p0.position.y;
                    s_prevHandY[1] = p1.position.y;
                    s_prevHandOk = true;
                }
            } else if (ls.y <= 0.40f) {
                s_prevHandOk = false;
            }
            if (ls.y < 0.42f || mag < 0.45f) s_runLatched = false;
            const float target = s_runLatched ? 1.0f : 0.0f;
            const float rate = target > s_sprintVal ? (dtS / 0.34f) : (dtS / 0.16f);
            s_sprintVal = target > s_sprintVal ? std::min(target, s_sprintVal + rate) : std::max(target, s_sprintVal - rate);
        } else {
            s_fwdFullSince = 0; s_flickStage = 0; s_runLatched = false; s_prevHandOk = false;
            const float dropRate = (fireHeld || adsHeld) ? 0.05f : 0.12f;
            s_sprintVal = std::max(0.0f, s_sprintVal - dtS / dropRate);
        }
        g_bonelabSprint01.store(s_sprintVal, std::memory_order_relaxed);
        g_sprinting.store(s_sprintVal > 0.35f, std::memory_order_relaxed);
    }

    // Keyboard, for controllers whose menu button the runtime does not bind (PSVR2 in SteamVR, issue #2): F2 = the VR
    // settings (works in BOTH gameplay AND main menu / pause), Esc = pause (Start) or out of the settings.
    {
        static bool f2Was, escWas;
        bool realFg = FocusIsRealForeground();
        bool xrFocused = xr.state == XR_SESSION_STATE_FOCUSED;
        bool f2 = (realFg || xrFocused) && (GetAsyncKeyState(VK_F2) & 0x8000);
        bool esc = (realFg || xrFocused) && (GetAsyncKeyState(VK_ESCAPE) & 0x8000);
        if (f2 && !f2Was && (!GameMoviePlaying() || g_setup.active)) { Log("vr: F2 -> VR settings"); SetupToggle(); }
        if (esc && !escWas) {
            if (g_setup.active) SetupToggle();
            else if (g_cfg.blockMouseKeyboard || !realFg) xr.startPulse = 8;   // (else the game gets the Esc itself)
        }
        f2Was = f2;
        escWas = esc;
    }

    // Docked "VR SETTINGS" / "CONTROLS" pills clicked on the game menu / pause screen
    {
        int btnAct = g_menuVrBtnClick.exchange(0);
        if (btnAct && !g_setup.active) {
            if (btnAct == 3) {
                g_page = 2;
            } else {
                g_page = 1;
                if (g_settingTab < 0 || g_settingTab >= 6) g_settingTab = 0;
                MenuSelectTab(g_settingTab, false);
            }
            SetupToggle();
        }
    }
    // Debug "vrmenu open|close|tab N"
    {
        int req = g_dbgMenuReq.exchange(0);
        int tab = g_dbgMenuTab.exchange(-1);
        g_dbgNetView.exchange(-1);
        if (tab >= 0 && tab < 6) {
            MenuSelectTab(tab, true);
            g_setup.dirty = true;
        }
        if (req == 1 && !g_setup.active) { g_page = 1; SetupToggle(); }
        else if (req == 2 && g_setup.active) SetupToggle();
    }

    // In Scaleform menus (not gameplay, not Bink movie, VR settings closed): right stick Y scrolls lists via mouse wheel
    if (!gameplay && !GameMoviePlaying() && !g_setup.active) {
        static DWORD s_wheelAt;
        if (fabsf(rs.y) > 0.35f && now - s_wheelAt > 80) {
            s_wheelAt = now;
            float prev = g_menuWheelAcc.load();
            g_menuWheelAcc.store(prev + (rs.y > 0 ? 1.5f : -1.5f));
        }
    } else {
        g_menuWheelAcc.store(0.0f);
    }

    // Controller-only fallback for VR settings (PSVR2 / Index / any controller where the menu button is unbound):
    // hold both thumbstick clicks together for 0.8 s (works in gameplay AND menus), or click both together to close.
    {
        static DWORD bothDownAt;
        static bool bothFired;
        bool both = GetBool(xr.btn[kLClick]) && GetBool(xr.btn[kRClick]);
        if (both) {
            if (!bothDownAt) { bothDownAt = now ? now : 1; bothFired = false; }
            if (g_setup.active && !bothFired) {
                Log("vr: LClick+RClick -> close VR settings");
                SetupToggle();
                bothFired = true;
            } else if (!g_setup.active && !GameMoviePlaying() && !bothFired && now - bothDownAt > 800) {
                Log("vr: LClick+RClick held -> VR settings");
                SetupToggle();
                bothFired = true;
            }
            // Don't transform or trigger ability while intentionally holding both sticks together.
            if (gameplay || g_setup.active)
                p.wButtons &= ~(XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB | XINPUT_GAMEPAD_LEFT_SHOULDER);
        } else {
            bothDownAt = 0;
            bothFired = false;
        }
    }

    // Menu button: short press = Start (pause). In gameplay, held 1.5 s = VR settings; Menu+A = VR settings anywhere;
    // outside gameplay held 0.6 s = Back.
    bool menu = GetBool(xr.btn[kMenu]);
    if (menu && !xr.menuWasDown) xr.menuDownAt = now;
    if (menu != xr.menuWasDown && g_cfg.logFps) Log("vr: menu button %s", menu ? "down" : "up");
    // the setup: menu button held + A (hard to hit by accident; also held 1.5 s alone in gameplay); any menu press leaves it
    if (g_setup.active && menu && !xr.menuWasDown) { SetupToggle(); xr.menuDownAt = 0; }
    static bool comboA;
    bool aNow = GetBool(xr.btn[kA]);
    if (menu && !GameMoviePlaying()) {
        if (aNow && !comboA && xr.menuDownAt) { SetupToggle(); xr.menuDownAt = 0; }
        p.wButtons &= ~XINPUT_GAMEPAD_A;   // (A is not a jump / select meanwhile)
    }
    comboA = aNow;
    if (menu && xr.menuDownAt && gameplay && now - xr.menuDownAt > 1500) { SetupToggle(); xr.menuDownAt = 0; }
    if (menu && xr.menuDownAt && !gameplay && now - xr.menuDownAt > 600) { xr.backPulse = 8; xr.menuDownAt = 0; }
    if (!menu && xr.menuWasDown && xr.menuDownAt) xr.startPulse = 8;
    xr.menuWasDown = menu;
    if (xr.startPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_START; xr.startPulse--; }
    if (xr.backPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_BACK; xr.backPulse--; }

    // While pointing at the docked "VR SETTINGS" button, keep A from also activating the game menu item behind it
    if (!gameplay && g_menuVrBtnHover.load()) p.wButtons &= ~XINPUT_GAMEPAD_A;
    if (!gameplay && !GameMoviePlaying() && !g_setup.active && (p.wButtons & XINPUT_GAMEPAD_A))
        NetMarkVoluntaryLeave(5000);

    if (gameplay) TrackWeaponSetup();
    if (g_setup.active) {
        if (!gameplay && g_page == 0) { g_page = 1; g_setup.dirty = true; }   // weapon cubes only exist in 3D gameplay
        if (GameMoviePlaying()) SetupToggle();
        else UpdateSetup(p, grip, now);
    } else if (g_calib.active) {
        // adjusting the grip (debug "calib"): the trigger confirms (does not shoot)
        bool fire = p.bRightTrigger > 150;
        if (fire && !g_calib.triggerWas) GripCalibrationConfirm(grip[0] > 0.6f);
        g_calib.triggerWas = fire;
        p.bRightTrigger = 0;
    }

    if (gameplay) UpdateGestures(p, now);
    else GunPoseOff();
    UpdateTransformHaptics(gameplay && !g_setup.active, now);
    VRUpdateHaptics(now, gameplay && !g_setup.active);

    // Zero gameplay pad outputs while calibrating / VR menu open so menus & grips never move/shoot/transform the pawn
    if (g_setup.active || g_calib.active || VRCameraAdjusting()) p = {};

    std::lock_guard<std::mutex> lock(g_padMutex);
    g_pad.active = true;
    g_pad.pad = p;
}

static bool g_retryLater;   // headset not available yet: try again in a few seconds

// Scoped capture of openxr_loader.dll's OutputDebugStringA output during failed xrCreateInstance calls
// so twfcvr.log records the exact loader reason (broken implicit API layer, missing DLL, etc.).
typedef VOID(WINAPI* PFN_OutputDebugStringA)(LPCSTR);
static PFN_OutputDebugStringA g_origOutputDebugStringA;
static thread_local std::vector<std::string>* t_xrDbgLines;

static VOID WINAPI HookOutputDebugStringA(LPCSTR s)
{
    if (t_xrDbgLines && s && *s && t_xrDbgLines->size() < 24) {
        std::string line(s);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (!line.empty()) t_xrDbgLines->push_back(std::move(line));
    }
    if (g_origOutputDebugStringA) g_origOutputDebugStringA(s);
}

static void EnsureXrLoaderDebugCapture()
{
    static bool done;
    if (done) return;
    done = true;
    // openxr_loader's LoaderLogger reads XR_LOADER_DEBUG once on first initialization.
    // Set "warn" (if user didn't already set it) so errors/warnings reach OutputDebugStringA.
    wchar_t cur[32] = {};
    if (!GetEnvironmentVariableW(L"XR_LOADER_DEBUG", cur, 32))
        SetEnvironmentVariableW(L"XR_LOADER_DEBUG", L"warn");
    MH_Initialize();
    if (MH_CreateHookApi(L"kernelbase", "OutputDebugStringA", (void*)HookOutputDebugStringA, (void**)&g_origOutputDebugStringA) == MH_OK ||
        MH_CreateHookApi(L"kernel32", "OutputDebugStringA", (void*)HookOutputDebugStringA, (void**)&g_origOutputDebugStringA) == MH_OK)
        MH_EnableHook(MH_ALL_HOOKS);
}

static std::atomic<float> g_stageLocalY{ 0.0f };
static std::atomic<float> g_stageStandEyeY{ 0.0f };
static std::atomic<bool>  g_stageFloorValid{ false };

static void UpdateStageFloor(XrTime t)
{
    if (!xr.stageSpace || !xr.localSpace || !t) return;
    static DWORD lastAt = 0;
    DWORD now = GetTickCount();
    if (lastAt && now - lastAt < 80) return;
    lastAt = now;
    XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
    if (XR_FAILED(xrLocateSpace(xr.localSpace, xr.stageSpace, t, &loc)) ||
        !(loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) return;
    float ly = loc.pose.position.y;
    if (!isfinite(ly) || ly < 0.70f || ly > 2.35f) return;
    float prevL = g_stageLocalY.load();
    bool recentered = fabsf(ly - prevL) > 0.10f;
    g_stageLocalY.store(ly);

    float standY = g_stageStandEyeY.load();
    if (recentered || standY < 0.70f) standY = ly;
    if (xr.viewSpace) {
        XrSpaceLocation vloc = { XR_TYPE_SPACE_LOCATION };
        if (XR_SUCCEEDED(xrLocateSpace(xr.viewSpace, xr.stageSpace, t, &vloc)) &&
            (vloc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
            isfinite(vloc.pose.position.y) && vloc.pose.position.y > standY && vloc.pose.position.y <= 2.25f) {
            standY += (vloc.pose.position.y - standY) * 0.25f;
        }
    }
    standY = std::max(1.05f, std::min(standY, 2.25f));
    g_stageStandEyeY.store(standY);
    if (!g_stageFloorValid.exchange(true) || recentered) {
        Log("vr: physical floor calibrated via STAGE (LOCAL origin %.2f m, standing eye %.2f m above real floor)", ly, standY);
    }
}

bool VRFloorCalibration(float& standingEyeM, float& stageBiasM)
{
    const bool hasStage = g_stageFloorValid.load();
    const float localY = g_stageLocalY.load();
    const float autoStand = hasStage ? g_stageStandEyeY.load() : 1.65f;
    standingEyeM = (g_cfg.playerHeight >= 0.90f && g_cfg.playerHeight <= 2.30f) ? g_cfg.playerHeight : autoStand;
    stageBiasM = hasStage ? (localY - autoStand) : 0.0f;
    if (stageBiasM < -1.0f) stageBiasM = -1.0f;
    if (stageBiasM > 1.0f) stageBiasM = 1.0f;
    return hasStage;
}

static XrResult CreateXrInstance(bool logDiagnostics = false)
{
    if (xr.instance) return XR_SUCCESS;
    EnsureXrLoaderDebugCapture();
    bool hasCyl = false;
    uint32_t extN = 0;
    if (XR_SUCCEEDED(xrEnumerateInstanceExtensionProperties(nullptr, 0, &extN, nullptr)) && extN > 0) {
        std::vector<XrExtensionProperties> props(extN, { XR_TYPE_EXTENSION_PROPERTIES });
        if (XR_SUCCEEDED(xrEnumerateInstanceExtensionProperties(nullptr, extN, &extN, props.data()))) {
            for (const auto& ep : props) {
                if (!strcmp(ep.extensionName, XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME)) {
                    hasCyl = true;
                    break;
                }
            }
        }
    }
    const char* exts[2] = { XR_KHR_D3D11_ENABLE_EXTENSION_NAME, XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME };
    XrInstanceCreateInfo ici = { XR_TYPE_INSTANCE_CREATE_INFO };
    strcpy_s(ici.applicationInfo.applicationName, "TWFC VR");
    strcpy_s(ici.applicationInfo.engineName, "UnrealEngine3");
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    ici.enabledExtensionCount = hasCyl ? 2u : 1u;
    ici.enabledExtensionNames = exts;
    std::vector<std::string> dbg;
    if (logDiagnostics) t_xrDbgLines = &dbg;
    XrResult r = xrCreateInstance(&ici, &xr.instance);
    if (XR_FAILED(r) && hasCyl) {
        hasCyl = false;
        ici.enabledExtensionCount = 1;
        r = xrCreateInstance(&ici, &xr.instance);
    }
    t_xrDbgLines = nullptr;
    if (XR_FAILED(r)) {
        xr.instance = XR_NULL_HANDLE;
        if (logDiagnostics)
            for (const std::string& l : dbg) Log("vr:   loader: %s", l.c_str());
        return r;
    }
    xr.hasCylinder = hasCyl;
    XrInstanceProperties ip = { XR_TYPE_INSTANCE_PROPERTIES };
    xrGetInstanceProperties(xr.instance, &ip);
    Log("vr: runtime %s %u.%u.%u (cylinder %s)", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion), XR_VERSION_MINOR(ip.runtimeVersion),
        XR_VERSION_PATCH(ip.runtimeVersion), xr.hasCylinder ? "on" : "quad-fallback");
    return r;
}

// ---- The game's render size from the headset's ----
// Each frame the game draws one eye into its back buffer, which is the size the game is told the screen is
// (registry.cpp, d3d9modes.cpp, focus.cpp) - fixed before the game reads it at startup. With RenderScale > 0 that
// size follows the headset: the runtime's recommended eye size (Virtual Desktop: its quality setting), at the same
// pixels per tangent area over the square frustum the game draws for both eyes (LocateEyes), times RenderScale, at most
// MaxRenderSize. The runtime is not asked at startup: the headset's name, recommended size and eyes' FOV are kept in
// twfcvr_headset.txt from the last session (written once one runs), so a new headset or Virtual Desktop quality applies
// from the next start; never seen one: RenderWidth/RenderHeight from the ini. (Asked at startup - an instance and its
// system made from DllMain on a thread of their own - and at 3456x3456 for Quest 3, the game ended at its first 3D
// frame in Virtual Desktop; MockXR ran at that size.)

static void SafeHeadsetName(char* name)
{
    for (char* c = name; *c; c++)
        if (*c == '\t' || *c == '\r' || *c == '\n') *c = ' ';
    if (!*name) strcpy_s(name, XR_MAX_SYSTEM_NAME_SIZE, "headset");
}

// The session's headset: its name and the recommended eye size (the larger eye's).
static bool QueryHeadset(char* name, int rec[2])
{
    XrSystemProperties sp = { XR_TYPE_SYSTEM_PROPERTIES };
    name[0] = 0;
    if (XR_SUCCEEDED(xrGetSystemProperties(xr.instance, xr.system, &sp))) strcpy_s(name, XR_MAX_SYSTEM_NAME_SIZE, sp.systemName);
    SafeHeadsetName(name);
    XrViewConfigurationView v[2] = { { XR_TYPE_VIEW_CONFIGURATION_VIEW }, { XR_TYPE_VIEW_CONFIGURATION_VIEW } };
    uint32_t n = 0;
    XrResult r = xrEnumerateViewConfigurationViews(xr.instance, xr.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &n, v);
    if (XR_FAILED(r) || !n) return false;
    rec[0] = rec[1] = 0;
    for (uint32_t i = 0; i < n && i < 2; i++) {
        rec[0] = std::max(rec[0], (int)v[i].recommendedImageRectWidth);
        rec[1] = std::max(rec[1], (int)v[i].recommendedImageRectHeight);
    }
    return rec[0] > 0 && rec[1] > 0;
}

// twfcvr_headset.txt: a line per headset - "name<TAB>recW recH<TAB>the eyes' FOV tangents (left eye: left right up
// down, then the right eye's)", the last one used first.
struct HeadsetLine { std::string name; int rec[2]; float tan[8]; };
static std::wstring HeadsetFile() { return ModDir() + L"twfcvr_headset.txt"; }

static std::vector<std::string> ReadHeadsetFile()
{
    std::vector<std::string> lines;
    FILE* f = _wfopen(HeadsetFile().c_str(), L"r");
    if (!f) return lines;
    char buf[512];
    while (fgets(buf, sizeof(buf), f)) {
        buf[strcspn(buf, "\r\n")] = 0;
        if (buf[0]) lines.push_back(buf);
    }
    fclose(f);
    return lines;
}

static bool ParseHeadsetLine(const std::string& s, HeadsetLine& h)
{
    size_t t = s.find('\t');
    if (t == std::string::npos) return false;
    h.name = s.substr(0, t);
    float* a = h.tan;
    return sscanf_s(s.c_str() + t + 1, "%d %d %f %f %f %f %f %f %f %f", &h.rec[0], &h.rec[1], &a[0], &a[1], &a[2], &a[3],
                    &a[4], &a[5], &a[6], &a[7]) == 10 && h.rec[0] > 0 && h.rec[1] > 0;
}

static bool IsLowVirtualMemory()
{
    static int low = -1;
    if (low < 0) {
        MEMORYSTATUSEX ms = { sizeof(ms) };
        GlobalMemoryStatusEx(&ms);
        low = ms.ullTotalVirtual <= (2560ULL << 20) ? 1 : 0;   // 2 GB non-LAA process (e.g. Steam DRM exe)
    }
    return low != 0;
}

static int MaxRenderSide()
{
    int cap = g_cfg.maxRenderSize > 0 ? std::max(g_cfg.maxRenderSize, 640) : 8192;
    // Steam's DRM-wrapped TWFC.exe cannot be patched with LAA (2 GB VA limit): cap render side at 1600
    // to leave generous 32-bit virtual address space headroom for long sessions and mission streaming.
    if (IsLowVirtualMemory() && cap > 1600) cap = 1600;
    return cap;
}

// The square back buffer's side for a headset: its recommended pixels per tangent area over the frustum LocateEyes
// draws (both eyes' FOV, symmetric, square; FovScale), times RenderScale, at most MaxRenderSize. (Per area: the
// recommended size need not have its FOV's shape - Virtual Desktop's Quest 3: 1123 pixels per unit up and down, 810
// across; the larger of the two gave 3456.)
static int RenderSideRaw(const int rec[2], const float* tan, float scale)
{
    float density = 0.0f, ext = 0.0f;
    for (int e = 0; e < 2; e++) {
        const float* t = tan + 4 * e;   // left right up down
        float area = (t[1] - t[0]) * (t[2] - t[3]);
        if (area > 1e-4f) density = std::max(density, sqrtf((float)rec[0] * (float)rec[1] / area));
        for (int i = 0; i < 4; i++) ext = std::max(ext, fabsf(t[i]));
    }
    ext = tanf(std::min(atanf(ext * g_cfg.fovScale), 1.39f));
    int s = (int)(2.0f * ext * density * scale + 4.0f) / 8 * 8;
    return std::max(s, 640);
}

static int RenderSideFor(const int rec[2], const float* tan) { return std::min(RenderSideRaw(rec, tan, g_cfg.renderScale), MaxRenderSide()); }

// The last headset seen (startup file, then the live session): the VR menu shows what a RenderScale would give.
static HeadsetLine g_rsHeadset;
static bool g_rsHaveHeadset = false;

// Called from DllMain, before the game reads its resolution: the last headset's size (the file's first line).
void VRRenderSizeStart()
{
    if (!g_cfg.vrEnabled || g_cfg.fakeHmd) return;
    if (g_cfg.renderScale <= 0.0f) {
        if (IsLowVirtualMemory()) {
            int cap = MaxRenderSide();
            if (g_cfg.renderWidth > cap || g_cfg.renderHeight > cap) {
                int nw = std::min(g_cfg.renderWidth, cap), nh = std::min(g_cfg.renderHeight, cap);
                Log("vr: 2 GB process address space - clamping RenderWidth/Height %dx%d to %dx%d",
                    g_cfg.renderWidth, g_cfg.renderHeight, nw, nh);
                g_cfg.renderWidth = nw;
                g_cfg.renderHeight = nh;
            }
        }
        return;
    }
    HeadsetLine h;
    for (const std::string& l : ReadHeadsetFile())
        if (ParseHeadsetLine(l, h)) {
            g_rsHeadset = h;
            g_rsHaveHeadset = true;
            g_cfg.renderWidth = g_cfg.renderHeight = RenderSideFor(h.rec, h.tan);
            Log("vr: render size %dx%d for %s, the last headset (recommended %dx%d per eye, RenderScale %.2f, at most %d)",
                g_cfg.renderWidth, g_cfg.renderHeight, h.name.c_str(), h.rec[0], h.rec[1], g_cfg.renderScale, MaxRenderSide());
            return;
        }
    if (IsLowVirtualMemory()) {
        int cap = MaxRenderSide();
        if (g_cfg.renderWidth > cap) g_cfg.renderWidth = cap;
        if (g_cfg.renderHeight > cap) g_cfg.renderHeight = cap;
    }
    Log("vr: render size: no headset seen yet - %dx%d from the ini, the headset's from the next start", g_cfg.renderWidth,
        g_cfg.renderHeight);
}

// Once a session runs: the eyes' FOV (and the size now recommended) written to twfcvr_headset.txt for the next start.
// False while the views are not there yet.
static bool SaveHeadsetFov(XrTime time)
{
    XrViewLocateInfo li = { XR_TYPE_VIEW_LOCATE_INFO };
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = time;
    li.space = xr.localSpace;
    XrViewState vs = { XR_TYPE_VIEW_STATE };
    XrView views[2] = { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } };
    uint32_t n = 0;
    if (XR_FAILED(xrLocateViews(xr.session, &li, &vs, 2, &n, views)) || n != 2) return false;
    for (const XrView& v : views)
        if (!(v.fov.angleRight > v.fov.angleLeft && v.fov.angleUp > v.fov.angleDown)) return false;
    char name[XR_MAX_SYSTEM_NAME_SIZE];
    int rec[2];
    if (!QueryHeadset(name, rec)) return true;
    float tan[8];
    for (int e = 0; e < 2; e++) {
        tan[4 * e + 0] = tanf(views[e].fov.angleLeft);
        tan[4 * e + 1] = tanf(views[e].fov.angleRight);
        tan[4 * e + 2] = tanf(views[e].fov.angleUp);
        tan[4 * e + 3] = tanf(views[e].fov.angleDown);
    }
    char line[512];
    sprintf_s(line, "%s\t%d %d\t%.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f", name, rec[0], rec[1], tan[0], tan[1], tan[2], tan[3],
              tan[4], tan[5], tan[6], tan[7]);
    int want = RenderSideFor(rec, tan);
    g_rsHeadset.name = name;
    memcpy(g_rsHeadset.rec, rec, sizeof(rec));
    memcpy(g_rsHeadset.tan, tan, sizeof(tan));
    g_rsHaveHeadset = true;
    Log("vr: headset %s: %dx%d per eye recommended; the game renders %dx%d, at RenderScale %.2f it would be %dx%d", name,
        rec[0], rec[1], g_cfg.renderWidth, g_cfg.renderHeight, g_cfg.renderScale, want, want);
    std::vector<std::string> lines = ReadHeadsetFile();
    if (!lines.empty() && lines[0] == line) return true;
    FILE* f = _wfopen(HeadsetFile().c_str(), L"w");
    if (!f) { Log("vr: cannot write twfcvr_headset.txt"); return true; }
    fprintf(f, "%s\n", line);
    HeadsetLine h;
    for (const std::string& l : lines)
        if (!ParseHeadsetLine(l, h) || h.name != name) fprintf(f, "%s\n", l.c_str());
    fclose(f);
    Log("vr: headset FOV saved (twfcvr_headset.txt)%s", g_cfg.renderScale > 0.0f && want != g_cfg.renderWidth ?
        " - the new render size applies from the next start" : "");
    return true;
}

// ---- A 32-bit OpenXR runtime ----
// The game is 32-bit, so the loader reads the 32-bit registry view's ActiveRuntime (WOW6432Node). SteamVR (and other
// runtimes) set only the 64-bit one when made the active runtime, though SteamVR ships a 32-bit build next to it
// (steamxr_win32.json -> bin\vrclient.dll): the loader then finds no runtime (XR_ERROR_RUNTIME_UNAVAILABLE, the game
// stayed flat - PSVR2 through SteamVR). Then a 32-bit manifest is looked for - next to the 64-bit active one, among
// the 32-bit view's AvailableRuntimes, SteamVR's own - and given to the loader by XR_RUNTIME_JSON.

static std::wstring RegString(HKEY root, const wchar_t* key, const wchar_t* value, REGSAM view)
{
    HKEY k;
    if (RegOpenKeyExW(root, key, 0, KEY_READ | view, &k) != ERROR_SUCCESS) return L"";
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD type = 0, size = sizeof(buf) - sizeof(wchar_t);
    LSTATUS s = RegQueryValueExW(k, value, nullptr, &type, (BYTE*)buf, &size);
    RegCloseKey(k);
    return s == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) ? buf : L"";
}

static std::wstring DirOf(const std::wstring& path)
{
    size_t s = path.find_last_of(L"\\/");
    return s == std::wstring::npos ? L"" : path.substr(0, s + 1);
}

// The manifest's runtime library, if it is a 32-bit (x86) DLL that exists.
static bool Is32BitRuntimeManifest(const std::wstring& json)
{
    FILE* f = _wfopen(json.c_str(), L"rb");
    if (!f) return false;
    std::string text;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && text.size() < 65536) text.append(buf, n);
    fclose(f);
    size_t p = text.find("\"library_path\"");
    if (p == std::string::npos || (p = text.find(':', p)) == std::string::npos || (p = text.find('"', p)) == std::string::npos)
        return false;
    std::string lib;
    for (p++; p < text.size() && text[p] != '"'; p++) {
        if (text[p] == '\\' && p + 1 < text.size()) p++;   // \\ and \/
        lib += text[p];
    }
    if (lib.empty()) return false;
    std::wstring path(lib.begin(), lib.end());
    bool absolute = path.size() > 1 && (path[1] == L':' || (path[0] == L'\\' && path[1] == L'\\'));
    if (!absolute) path = DirOf(json) + path;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    IMAGE_DOS_HEADER dos = {};
    IMAGE_FILE_HEADER fh = {};
    DWORD got = 0, sig = 0;
    bool ok = ReadFile(h, &dos, sizeof(dos), &got, nullptr) && got == sizeof(dos) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
              SetFilePointer(h, dos.e_lfanew, nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER &&
              ReadFile(h, &sig, sizeof(sig), &got, nullptr) && sig == IMAGE_NT_SIGNATURE &&
              ReadFile(h, &fh, sizeof(fh), &got, nullptr) && got == sizeof(fh) && fh.Machine == IMAGE_FILE_MACHINE_I386;
    CloseHandle(h);
    return ok;
}

// SteamVR's folder (openvrpaths.vrpath, written by SteamVR: "runtime" : [ "<folder>" ]).
static std::wstring SteamVRFolder()
{
    wchar_t la[MAX_PATH];
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH)) return L"";
    FILE* f = _wfopen((std::wstring(la) + L"\\openvr\\openvrpaths.vrpath").c_str(), L"rb");
    if (!f) return L"";
    std::string text;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && text.size() < 65536) text.append(buf, n);
    fclose(f);
    size_t p = text.find("\"runtime\"");
    if (p == std::string::npos || (p = text.find('[', p)) == std::string::npos || (p = text.find('"', p)) == std::string::npos)
        return L"";
    std::string dir;
    for (p++; p < text.size() && text[p] != '"'; p++) {
        if (text[p] == '\\' && p + 1 < text.size()) p++;
        dir += text[p];
    }
    if (dir.empty()) return L"";
    int wn = MultiByteToWideChar(CP_UTF8, 0, dir.c_str(), -1, nullptr, 0);
    std::wstring w(wn, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, dir.c_str(), -1, &w[0], wn);
    w.resize(wcslen(w.c_str()));
    if (!w.empty() && w.back() != L'\\' && w.back() != L'/') w += L'\\';
    return w;
}

static bool SamePath(const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) == 0; }

// The 32-bit runtime manifests to try, best first. g_rt[i] = "" means the loader's own choice (the 32-bit ActiveRuntime).
static std::vector<std::wstring> g_rt;
static bool g_rtUser;    // XR_RUNTIME_JSON set by the user: left alone
static bool g_rtLogged;  // the first round's failures are logged
static bool g_bypassApiLayers;   // broken 32-bit implicit API layer detected: bypass for this process
static std::vector<std::wstring> g_layerDisableEnvs;

static std::wstring JsonStringField(const std::string& text, const char* field)
{
    std::string key = std::string("\"") + field + "\"";
    size_t p = text.find(key);
    if (p == std::string::npos || (p = text.find(':', p + key.size())) == std::string::npos || (p = text.find('"', p)) == std::string::npos)
        return L"";
    std::string val;
    for (p++; p < text.size() && text[p] != '"'; p++) {
        if (text[p] == '\\' && p + 1 < text.size()) p++;
        val += text[p];
    }
    if (val.empty()) return L"";
    int wn = MultiByteToWideChar(CP_UTF8, 0, val.c_str(), -1, nullptr, 0);
    std::wstring w(wn, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, val.c_str(), -1, &w[0], wn);
    w.resize(wcslen(w.c_str()));
    return w;
}

// Inspects enabled 32-bit OpenXR implicit API layers (HKLM/HKCU WOW6432Node). A single broken, deleted, or
// 64-bit implicit layer makes openxr_loader abort xrCreateInstance with -32 (XR_ERROR_FILE_ACCESS_ERROR)
// for EVERY runtime (issue #1). Records their disable_environment names and logs their status.
static void InspectImplicitApiLayers()
{
    g_layerDisableEnvs.clear();
    const struct { HKEY root; const char* tag; } hives[] = {
        { HKEY_LOCAL_MACHINE, "HKLM" }, { HKEY_CURRENT_USER, "HKCU" }
    };
    int count = 0;
    for (const auto& h : hives) {
        HKEY k = nullptr;
        if (RegOpenKeyExW(h.root, L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", 0, KEY_READ | KEY_WOW64_32KEY, &k) != ERROR_SUCCESS)
            continue;
        wchar_t name[MAX_PATH * 2];
        for (DWORD i = 0;; i++) {
            DWORD nlen = MAX_PATH * 2, type = 0, val = 1, vlen = sizeof(val);
            if (RegEnumValueW(k, i, name, &nlen, nullptr, &type, (BYTE*)&val, &vlen) != ERROR_SUCCESS) break;
            if (type != REG_DWORD || val != 0) continue;   // 0 = enabled
            count++;
            std::wstring json(name);
            FILE* f = _wfopen(json.c_str(), L"rb");
            if (!f) {
                Log("vr: 32-bit implicit API layer (%s): '%ls' (MISSING JSON - causes xrCreateInstance -32)", h.tag, json.c_str());
                continue;
            }
            std::string text;
            char buf[4096];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && text.size() < 65536) text.append(buf, n);
            fclose(f);
            bool ok32 = Is32BitRuntimeManifest(json);
            std::wstring dis = JsonStringField(text, "disable_environment");
            if (!dis.empty()) g_layerDisableEnvs.push_back(dis);
            Log("vr: 32-bit implicit API layer (%s): '%ls' (%s%s%ls)", h.tag, json.c_str(),
                ok32 ? "ok 32-bit" : "BROKEN/non-32-bit DLL - may cause xrCreateInstance -32",
                dis.empty() ? "" : ", disable=", dis.c_str());
        }
        RegCloseKey(k);
    }
    if (!count) Log("vr: 32-bit implicit API layers: none");
}

static void RuntimeAdd(const std::wstring& json)
{
    if (json.empty() || !Is32BitRuntimeManifest(json)) return;
    for (const std::wstring& c : g_rt) if (SamePath(c, json)) return;
    g_rt.push_back(json);
}

static bool ProcessElevated()
{
    HANDLE t;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return false;
    TOKEN_ELEVATION e = {};
    DWORD n = 0;
    bool r = GetTokenInformation(t, TokenElevation, &e, sizeof(e), &n) && e.TokenIsElevated;
    CloseHandle(t);
    return r;
}

// Once, before the first xrCreateInstance. The runtime the user picked is the 64-bit ActiveRuntime (SteamVR, Meta, VD
// set it; SteamVR sets only that one); its own 32-bit build (next to it) comes first, then the 32-bit ActiveRuntime,
// the 32-bit AvailableRuntimes, SteamVR's, the usual folders. A 32-bit ActiveRuntime of another runtime (left by one
// used before) is not taken over the picked one: it may point at a deleted file (-32 XR_ERROR_FILE_ACCESS_ERROR, issue
// #1's log) or at a runtime that is not running.
static void RuntimePrepare()
{
    static bool done;
    if (done) return;
    done = true;
    InspectImplicitApiLayers();
    wchar_t env[MAX_PATH * 2] = {};
    if (GetEnvironmentVariableW(L"XR_RUNTIME_JSON", env, MAX_PATH * 2)) {
        g_rtUser = true;
        Log("vr: XR_RUNTIME_JSON is set (%ls) - using that runtime", env);
        return;
    }
    const wchar_t* kKey = L"SOFTWARE\\Khronos\\OpenXR\\1";
    std::wstring active64 = RegString(HKEY_LOCAL_MACHINE, kKey, L"ActiveRuntime", KEY_WOW64_64KEY);
    std::wstring active32 = RegString(HKEY_LOCAL_MACHINE, kKey, L"ActiveRuntime", KEY_WOW64_32KEY);
    bool ok32 = !active32.empty() && Is32BitRuntimeManifest(active32);
    Log("vr: OpenXR runtimes: 64-bit '%ls', 32-bit '%ls'%s", active64.c_str(), active32.c_str(),
        active32.empty() ? " (none: the game is 32-bit)" : ok32 ? "" : " (no 32-bit runtime DLL there)");
    // the picked runtime's own 32-bit build (SteamVR: steamxr_win32.json, VD: *-32.json, Meta: oculus_openxr_32.json)
    std::wstring dir = DirOf(active64);
    if (!dir.empty()) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"*.json").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do RuntimeAdd(dir + fd.cFileName); while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    // the registered 32-bit one: already in the list (the picked runtime's), else after it (another runtime's)
    bool listed = false;
    for (const std::wstring& c : g_rt) listed = listed || SamePath(c, active32);
    if (ok32 && !listed) g_rt.push_back(L"");
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1\\AvailableRuntimes", 0, KEY_READ | KEY_WOW64_32KEY, &k) ==
        ERROR_SUCCESS) {
        wchar_t name[MAX_PATH * 2];
        for (DWORD i = 0;; i++) {
            DWORD nlen = MAX_PATH * 2, type = 0, val = 1, vlen = sizeof(val);
            if (RegEnumValueW(k, i, name, &nlen, nullptr, &type, (BYTE*)&val, &vlen) != ERROR_SUCCESS) break;
            if (type == REG_DWORD && val == 0 && !(ok32 && SamePath(name, active32))) RuntimeAdd(name);
        }
        RegCloseKey(k);
    }
    std::wstring svr = SteamVRFolder();
    if (!svr.empty()) RuntimeAdd(svr + L"steamxr_win32.json");
    wchar_t pf[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"ProgramW6432", pf, MAX_PATH) || GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH)) {
        RuntimeAdd(std::wstring(pf) + L"\\Virtual Desktop Streamer\\OpenXR\\virtualdesktop-openxr-32.json");
        RuntimeAdd(std::wstring(pf) + L"\\Meta Horizon\\Support\\oculus-runtime\\oculus_openxr_32.json");
        RuntimeAdd(std::wstring(pf) + L"\\Oculus\\Support\\oculus-runtime\\oculus_openxr_32.json");
    }
    if (GetEnvironmentVariableW(L"ProgramFiles(x86)", pf, MAX_PATH))
        RuntimeAdd(std::wstring(pf) + L"\\Steam\\steamapps\\common\\SteamVR\\steamxr_win32.json");
    if (g_rt.empty()) {
        Log("vr: no 32-bit OpenXR runtime found - the game is 32-bit and needs one (SteamVR, Virtual Desktop, Meta)");
        g_rt.push_back(L"");
    }
    for (size_t i = 0; i < g_rt.size(); i++)
        Log("vr: runtime choice %u: %ls", (unsigned)i + 1, g_rt[i].empty() ? (L"the registered one: " + active32).c_str() : g_rt[i].c_str());
    if (ProcessElevated() && !g_rt[0].empty())
        Log("vr: WARNING the game runs as administrator - the OpenXR loader then ignores the runtime the mod picks; "
            "start it without admin rights");
}

static bool IsLikelyApiLayerError(XrResult r)
{
    return r == XR_ERROR_FILE_ACCESS_ERROR || r == XR_ERROR_FILE_CONTENTS_INVALID ||
           r == XR_ERROR_API_LAYER_NOT_PRESENT || r == XR_ERROR_RUNTIME_FAILURE ||
           r == XR_ERROR_VALIDATION_FAILURE || r == XR_ERROR_INITIALIZATION_FAILED;
}

static XrResult TryRuntimePass(bool bypassLayers, bool logDiag, bool& anyLayerError)
{
    anyLayerError = false;
    std::wstring savedLayerPath, savedEnableLayers;
    bool hadLayerPath = false, hadEnableLayers = false;
    if (bypassLayers) {
        for (const std::wstring& env : g_layerDisableEnvs) SetEnvironmentVariableW(env.c_str(), L"1");
        wchar_t lp[MAX_PATH * 4] = {};
        if (GetEnvironmentVariableW(L"XR_API_LAYER_PATH", lp, MAX_PATH * 4)) {
            savedLayerPath = lp;
            hadLayerPath = true;
            SetEnvironmentVariableW(L"XR_API_LAYER_PATH", nullptr);
        }
        if (GetEnvironmentVariableW(L"XR_ENABLE_API_LAYERS", lp, MAX_PATH * 4)) {
            savedEnableLayers = lp;
            hadEnableLayers = true;
            SetEnvironmentVariableW(L"XR_ENABLE_API_LAYERS", nullptr);
        }
        RegistrySetHideXrImplicitLayers(true);
    }
    auto restoreBypass = [&]() {
        if (bypassLayers) {
            RegistrySetHideXrImplicitLayers(false);
            if (hadLayerPath) SetEnvironmentVariableW(L"XR_API_LAYER_PATH", savedLayerPath.c_str());
            if (hadEnableLayers) SetEnvironmentVariableW(L"XR_ENABLE_API_LAYERS", savedEnableLayers.c_str());
        }
    };
    XrResult first = XR_SUCCESS;
    if (g_rtUser) {
        first = CreateXrInstance(logDiag);
        if (XR_FAILED(first) && IsLikelyApiLayerError(first)) anyLayerError = true;
    } else {
        for (size_t i = 0; i < g_rt.size(); i++) {
            SetEnvironmentVariableW(L"XR_RUNTIME_JSON", g_rt[i].empty() ? nullptr : g_rt[i].c_str());
            XrResult r = CreateXrInstance(logDiag);
            if (XR_SUCCEEDED(r)) {
                Log("vr: OpenXR instance from runtime choice %u%s", (unsigned)i + 1,
                    bypassLayers ? " (32-bit implicit API layers bypassed)" : "");
                if (i > 0) std::rotate(g_rt.begin(), g_rt.begin() + i, g_rt.begin() + i + 1);   // (this one first next time)
                restoreBypass();
                return r;
            }
            if (logDiag) Log("vr: runtime choice %u%s: xrCreateInstance %d", (unsigned)i + 1,
                             bypassLayers ? " (layers bypassed)" : "", (int)r);
            if (IsLikelyApiLayerError(r)) anyLayerError = true;
            if (i == 0) first = r;
        }
        SetEnvironmentVariableW(L"XR_RUNTIME_JSON", g_rt[0].empty() ? nullptr : g_rt[0].c_str());
    }
    restoreBypass();
    return first;
}

// Each try: the choices in order until one makes an instance (a runtime that is not running yet fails them all -
// tried again later from the first). If all runtimes fail with a layer/file access error (-32 etc.), retry once
// with 32-bit implicit OpenXR API layers bypassed for this process (never modifying the user's registry).
static XrResult CreateXrInstanceAnyRuntime()
{
    if (xr.instance) return XR_SUCCESS;
    RuntimePrepare();
    bool anyLayerError = false;
    XrResult r = TryRuntimePass(g_bypassApiLayers, !g_rtLogged, anyLayerError);
    if (XR_SUCCEEDED(r)) { g_rtLogged = true; return r; }
    if (!g_bypassApiLayers && anyLayerError) {
        if (!g_rtLogged)
            Log("vr: all runtimes failed (%d) - retrying with 32-bit implicit OpenXR API layers bypassed for this process", (int)r);
        bool dummy = false;
        XrResult r2 = TryRuntimePass(true, !g_rtLogged, dummy);
        if (XR_SUCCEEDED(r2)) {
            g_bypassApiLayers = true;
            g_rtLogged = true;
            return r2;
        }
        r = r2;
    }
    g_rtLogged = true;
    return r;
}

static bool InitXR(ID3D11Device* dev)
{
    g_retryLater = false;
    if (!xr.instance) {
        XrResult r = CreateXrInstanceAnyRuntime();
        if (XR_FAILED(r)) {
            // No runtime running (e.g. Virtual Desktop streamer closed) - keep polling.
            Log("vr: xrCreateInstance failed: %d (will retry)", (int)r);
            g_retryLater = true;
            return false;
        }
    }

    XrSystemGetInfo sgi = { XR_TYPE_SYSTEM_GET_INFO };
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrResult sr = xrGetSystem(xr.instance, &sgi, &xr.system);
    if (sr == XR_ERROR_FORM_FACTOR_UNAVAILABLE) {
        static bool logged;
        if (!logged) Log("vr: headset not connected yet - the game runs flat until it is");
        logged = true;
        g_retryLater = true;
        return false;
    }
    XR_CHECK(sr);
    Log("vr: headset found");

    PFN_xrGetD3D11GraphicsRequirementsKHR getReq = nullptr;
    XR_CHECK(xrGetInstanceProcAddr(xr.instance, "xrGetD3D11GraphicsRequirementsKHR", (PFN_xrVoidFunction*)&getReq));
    XrGraphicsRequirementsD3D11KHR req = { XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR };
    XR_CHECK(getReq(xr.instance, xr.system, &req));

    IDXGIDevice* dxgiDev = nullptr;
    IDXGIAdapter* adapter = nullptr;
    DXGI_ADAPTER_DESC ad = {};
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev)) && SUCCEEDED(dxgiDev->GetAdapter(&adapter)))
        adapter->GetDesc(&ad);
    SafeRelease(adapter); SafeRelease(dxgiDev);
    if (memcmp(&ad.AdapterLuid, &req.adapterLuid, sizeof(LUID)) != 0)
        Log("vr: WARNING game GPU (%ls, LUID %08X:%08X) is not the headset GPU (LUID %08X:%08X)", ad.Description,
            (unsigned)ad.AdapterLuid.HighPart, (unsigned)ad.AdapterLuid.LowPart,
            (unsigned)req.adapterLuid.HighPart, (unsigned)req.adapterLuid.LowPart);

    // Enable D3D11 multithread protection before xrCreateSession: Meta Quest Link (LibOVRRT32_1) accesses the
    // graphics device/context from its compositor threads and crashes if multithread protection is disabled.
    UINT devFlags = dev->GetCreationFlags();
    D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
    BOOL mtPrev = FALSE;
    ID3D10Multithread* mt = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D10Multithread), (void**)&mt)) && mt) {
        mtPrev = mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }
    ID3D11DeviceContext* imm = nullptr;
    dev->GetImmediateContext(&imm);
    if (imm) {
        ID3D10Multithread* cmt = nullptr;
        if (SUCCEEDED(imm->QueryInterface(__uuidof(ID3D10Multithread), (void**)&cmt)) && cmt) {
            cmt->SetMultithreadProtected(TRUE);
            cmt->Release();
        }
        imm->Release();
    }
    Log("vr: D3D11 device fl 0x%X flags 0x%X multithread %d -> 1", (unsigned)fl, devFlags, (int)mtPrev);

    XrGraphicsBindingD3D11KHR gb = { XR_TYPE_GRAPHICS_BINDING_D3D11_KHR };
    gb.device = dev;
    XrSessionCreateInfo sci = { XR_TYPE_SESSION_CREATE_INFO };
    sci.next = &gb;
    sci.systemId = xr.system;
    XR_CHECK(xrCreateSession(xr.instance, &sci, &xr.session));

    XrReferenceSpaceCreateInfo rs = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rs.poseInReferenceSpace.orientation.w = 1.0f;
    XR_CHECK(xrCreateReferenceSpace(xr.session, &rs, &xr.localSpace));

    xr.device = dev;
    dev->AddRef();
    if (!xr.blit.Init(dev)) return false;
    if (!InitInput()) Log("vr: input init failed - controllers disabled");
    Log("vr: session created");
    return true;
}

// One OpenXR swapchain plus render target views (theater screen, left eye, right eye).
struct Chain {
    XrSwapchain sc = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageD3D11KHR> images;
    std::vector<ID3D11RenderTargetView*> rtvs;
    uint32_t width = 0, height = 0;
};
static Chain g_theater, g_eyes[2];

static bool PickFormat()
{
    if (xr.format) return true;
    uint32_t n = 0;
    xrEnumerateSwapchainFormats(xr.session, 0, &n, nullptr);
    std::vector<int64_t> fmts(n);
    xrEnumerateSwapchainFormats(xr.session, n, &n, fmts.data());
    // Prefer sRGB formats: the game's back buffer holds gamma-encoded colour, we write it through a UNORM view.
    const int64_t prefer[] = { DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM,
                               DXGI_FORMAT_B8G8R8A8_UNORM };
    for (int64_t p : prefer) {
        for (int64_t f : fmts) if (f == p) { xr.format = f; break; }
        if (xr.format) break;
    }
    if (!xr.format) Log("vr: no usable swapchain format");
    return xr.format != 0;
}

static void DestroyChain(Chain& c)
{
    for (auto* r : c.rtvs) SafeRelease(r);
    c.rtvs.clear();
    c.images.clear();
    if (c.sc) { xrDestroySwapchain(c.sc); c.sc = XR_NULL_HANDLE; }
    c.width = c.height = 0;
}

static bool CreateChain(Chain& c, UINT w, UINT h)
{
    DestroyChain(c);
    if (!PickFormat()) return false;
    XrSwapchainCreateInfo ci = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = xr.format;
    ci.sampleCount = 1;
    ci.width = w;
    ci.height = h;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    XR_CHECK(xrCreateSwapchain(xr.session, &ci, &c.sc));
    uint32_t n = 0;
    xrEnumerateSwapchainImages(c.sc, 0, &n, nullptr);
    c.images.assign(n, { XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR });
    XR_CHECK(xrEnumerateSwapchainImages(c.sc, n, &n, (XrSwapchainImageBaseHeader*)c.images.data()));

    DXGI_FORMAT unorm = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_R8G8B8A8_UNORM
                      : xr.format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ? DXGI_FORMAT_B8G8R8A8_UNORM : (DXGI_FORMAT)xr.format;
    xr.linearize = false;
    for (auto& img : c.images) {
        D3D11_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = unorm;
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        ID3D11RenderTargetView* rtv = nullptr;
        HRESULT hr = xr.device->CreateRenderTargetView(img.texture, &rd, &rtv);
        if (FAILED(hr) || !rtv) {
            // Texture is not typeless: write through the sRGB view and linearise in the shader instead.
            rd.Format = (DXGI_FORMAT)xr.format;
            xr.linearize = true;
            hr = xr.device->CreateRenderTargetView(img.texture, &rd, &rtv);
        }
        if (FAILED(hr) || !rtv) {
            D3D11_TEXTURE2D_DESC td = {};
            if (img.texture) img.texture->GetDesc(&td);
            Log("vr: CreateRenderTargetView failed (%08lX) for swapchain tex %ux%u fmt %d bind 0x%X",
                (unsigned long)hr, td.Width, td.Height, (int)td.Format, td.BindFlags);
            DestroyChain(c);
            return false;
        }
        c.rtvs.push_back(rtv);
    }
    c.width = w;
    c.height = h;
    Log("vr: swapchain %ux%u format %d images %u linearize %d", w, h, (int)xr.format, n, xr.linearize);
    return true;
}

static void DrawSetupCubes(ID3D11DeviceContext* imm, ID3D11RenderTargetView* rtv, UINT w, UINT h, const XrPosef& eye, const XrFovf& fov);
static const XrPosef* g_overlayPose;   // set while an eye image is copied: things drawn into it (setup cubes)
static int g_overlayEye = -1;          // active eye slot (0 or 1) while CopyToChain runs
static XrFovf g_overlayFov;
static ID3D11ShaderResourceView* g_overlayHud;   // this frame's HUD layer for the eyes (markers, names) or null
static float g_overlayHudScale = 1.0f;           // EyeFrame::hudScale (Canvas::Project spread factor)

// The format to read a texture through (dgVoodoo's D3D9 backbuffer texture is typeless).
static DXGI_FORMAT ReadFormat(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    default: return f;
    }
}

// Persistent scratch texture + SRV used when the source backbuffer is MSAA or not directly bindable as an SRV
// (such as DXGI's swapchain backbuffer). Reusing one texture avoids creating/destroying a ~13 MB Texture2D 180x/s
// (which causes driver deferred-free stutter and 32-bit VA fragmentation over long sessions), without ever holding
// a COM reference to the swapchain's own buffer across Present.
static struct ScratchCopy {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    UINT w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;

    void Reset() { SafeRelease(srv); SafeRelease(tex); w = h = 0; fmt = DXGI_FORMAT_UNKNOWN; }

    bool Ensure(ID3D11Device* dev, UINT width, UINT height, DXGI_FORMAT format)
    {
        if (tex && srv && w == width && h == height && fmt == format) return true;
        Reset();
        D3D11_TEXTURE2D_DESC cd = {};
        cd.Width = width;
        cd.Height = height;
        cd.MipLevels = 1;
        cd.ArraySize = 1;
        cd.Format = format;
        cd.SampleDesc = { 1, 0 };
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&cd, nullptr, &tex)) || !tex) { Reset(); return false; }
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = ReadFormat(format);
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(dev->CreateShaderResourceView(tex, &sd, &srv)) || !srv) { Reset(); return false; }
        w = width;
        h = height;
        fmt = format;
        Log("vr: reusable blit copy texture %ux%u fmt %d", w, h, (int)fmt);
        return true;
    }
} g_copyScratch;

// Copies the game's back buffer into the next image of a swapchain (or, with scopeRect, a part of it into a
// size x size round scope image; with scopeRect == nullptr and size > 0, caps the swapchain's longest side to
// `size` preserving aspect ratio; with reproj, reprojects UE3's levelled symmetric frustum into the eye's exact
// native OpenXR frustum and head roll).
static bool CopyToChain(Chain& c, ID3D11Texture2D* bb, const float* scopeRect = nullptr, UINT size = 0, const EyeReproj* reproj = nullptr)
{
    D3D11_TEXTURE2D_DESC bd;
    bb->GetDesc(&bd);
    UINT cw = bd.Width, ch = bd.Height;
    if (size) {
        if (scopeRect) {
            cw = ch = size;
        } else if (cw > size || ch > size) {
            if (cw >= ch) {
                ch = std::max(4u, (UINT)((uint64_t)bd.Height * size / bd.Width) & ~3u);
                cw = size;
            } else {
                cw = std::max(4u, (UINT)((uint64_t)bd.Width * size / bd.Height) & ~3u);
                ch = size;
            }
        }
    }
    if (!c.sc || c.width != cw || c.height != ch)
        if (!CreateChain(c, cw, ch)) return false;

    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrAcquireSwapchainImage(c.sc, &ai, &idx))) return false;
    if (XR_FAILED(xrWaitSwapchainImage(c.sc, &wi))) return false;

    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11ShaderResourceView* ownedSrv = nullptr;
    if (bd.SampleDesc.Count > 1) {
        DXGI_FORMAT rf = ReadFormat(bd.Format);
        if (g_copyScratch.Ensure(xr.device, bd.Width, bd.Height, rf)) {
            imm->ResolveSubresource(g_copyScratch.tex, 0, bb, 0, rf);
            srv = g_copyScratch.srv;
        }
    } else {
        if (bd.BindFlags & D3D11_BIND_SHADER_RESOURCE) {
            D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.Format = ReadFormat(bd.Format);
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = 1;
            if (SUCCEEDED(xr.device->CreateShaderResourceView(bb, &sd, &ownedSrv)))
                srv = ownedSrv;
        }
        if (!srv && g_copyScratch.Ensure(xr.device, bd.Width, bd.Height, bd.Format)) {
            imm->CopyResource(g_copyScratch.tex, bb);
            srv = g_copyScratch.srv;
        }
    }
    if (srv) xr.blit.Draw(xr.device, imm, srv, c.rtvs[idx], c.width, c.height, xr.linearize, false, scopeRect, false, false, 1.0f, reproj);
    if (g_overlayPose && !scopeRect) {
        // the HUD's moving parts (waypoints, names over teammates, lock-on marks): drawn by the game for this eye's
        // view, so they sit at their place in depth - into the eye image, not onto the panel
        if (g_overlayHud) {
            if (reproj) {
                EyeReproj hudReproj = *reproj;
                hudReproj.uvScale = g_overlayHudScale;
                xr.blit.Draw(xr.device, imm, g_overlayHud, c.rtvs[idx], c.width, c.height, xr.linearize, true, nullptr, true, false,
                             1.0f, &hudReproj);
            } else {
                xr.blit.Draw(xr.device, imm, g_overlayHud, c.rtvs[idx], c.width, c.height, xr.linearize, true, nullptr, true, false,
                             1.0f / std::max(g_overlayHudScale, 0.01f));
            }
        }
        // (the setup's zone marks are compositor quads now - BuildZoneMark: drawing them into the eye image here
        // stopped the frames on the real runtime, black screen)
    }
    SafeRelease(ownedSrv); SafeRelease(imm);
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(c.sc, &ri);
    return true;
}


// Rotation with the given axes (columns x, y, z; orthonormal) as a quaternion.
static XrQuaternionf BasisToQuat(XrVector3f x, XrVector3f y, XrVector3f z)
{
    float tr = x.x + y.y + z.z;
    if (tr > 0) { float s = sqrtf(tr + 1.0f) * 2; return { (y.z - z.y) / s, (z.x - x.z) / s, (x.y - y.x) / s, 0.25f * s }; }
    if (x.x > y.y && x.x > z.z) { float s = sqrtf(1.0f + x.x - y.y - z.z) * 2; return { 0.25f * s, (y.x + x.y) / s, (z.x + x.z) / s, (y.z - z.y) / s }; }
    if (y.y > z.z) { float s = sqrtf(1.0f + y.y - x.x - z.z) * 2; return { (y.x + x.y) / s, 0.25f * s, (z.y + y.z) / s, (z.x - x.z) / s }; }
    float s = sqrtf(1.0f + z.z - x.x - y.y) * 2;
    return { (z.x + x.z) / s, (z.y + y.z) / s, 0.25f * s, (x.y - y.x) / s };
}

// ---------------------------------------------------------------------------------------------
// Weapon wheel (like Half-Life: Alyx): hold a grip and a ring of choices appears around that hand; move the hand
// onto one and let go to take it. Right hand: the weapons, and the melee weapon (it then stays in the hand and you
// fight by swinging it); a short squeeze just takes the next weapon. Left hand (grip away from the weapon's
// front): melee weapon or empty hand - a gun in the right hand and a melee weapon in the left.
// ---- In-game UTexture2D icon cache (extracted directly from WFC UI_GFxHud_p textures on the game thread) ----
struct GameIconBitmap {
    int w = 0, h = 0;
    int bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
    std::vector<uint32_t> rgba;   // packed 0xAABBGGRR from GameTexturePixels
};
static std::mutex g_gameIconMtx;
static std::unordered_map<std::string, GameIconBitmap> g_gameIconCache;
static std::unordered_map<std::string, DWORD> g_gameIconMissAt;
static std::vector<std::string> g_gameIconPending;
static std::atomic<uint32_t> g_gameIconRev{ 1 };

static void EnqueueGameIconNames(const std::vector<std::string>& names)
{
    if (names.empty()) return;
    DWORD now = GetTickCount();
    std::lock_guard<std::mutex> g(g_gameIconMtx);
    for (const auto& nm : names) {
        if (nm.empty()) continue;
        if (g_gameIconCache.count(nm)) continue;
        auto itM = g_gameIconMissAt.find(nm);
        if (itM != g_gameIconMissAt.end() && now - itM->second < 3000u) continue;
        bool dup = false;
        for (const auto& p : g_gameIconPending) if (p == nm) { dup = true; break; }
        if (!dup && g_gameIconPending.size() < 48) g_gameIconPending.push_back(nm);
    }
}

static bool TryGetCachedGameIcon(const std::vector<std::string>& cands, GameIconBitmap& out)
{
    if (cands.empty()) return false;
    {
        std::lock_guard<std::mutex> g(g_gameIconMtx);
        for (const auto& nm : cands) {
            auto it = g_gameIconCache.find(nm);
            if (it != g_gameIconCache.end()) {
                out = it->second;
                return true;
            }
        }
    }
    EnqueueGameIconNames(cands);
    return false;
}

static std::string WideToAscii(const wchar_t* s)
{
    std::string r;
    if (!s) return r;
    for (const wchar_t* p = s; *p && r.size() < 96; ++p)
        r.push_back((*p >= 32 && *p < 127) ? (char)*p : '_');
    return r;
}

static std::vector<std::string> ResolveWeaponIconCandidates(int item, const wchar_t* cls, const wchar_t* lbl)
{
    std::vector<std::string> c;
    if (item == -3 /*kItemEmpty*/) return c;
    if (item == -1 /*kItemMelee*/) {
        c.push_back("UI_GFxHud_p.death_Melee");
        return c;
    }
    std::string cs = WideToAscii(cls);
    if (!cs.empty()) {
        c.push_back("UI_GFxHud_p." + cs);
        for (const char* vSuf : { "Plane", "Jet" }) {
            size_t vLen = strlen(vSuf);
            if (cs.size() > vLen && cs.compare(cs.size() - vLen, vLen, vSuf) == 0) {
                std::string stem = cs.substr(0, cs.size() - vLen);
                c.push_back("UI_GFxHud_p." + stem + "Vehicle");
                if (stem.rfind("TnWeapon", 0) == 0)
                    c.push_back("UI_GFxHud_p.death_" + stem.substr(8) + "Vehicle");
            }
        }
        std::string st = cs;
        for (const char* suf : { "_SP", "_MP", "_Player", "Player", "_Base", "Base" }) {
            size_t sl = strlen(suf);
            if (st.size() > sl && st.compare(st.size() - sl, sl, suf) == 0) {
                st.resize(st.size() - sl);
                c.push_back("UI_GFxHud_p." + st);
            }
        }
        if (st.rfind("TnWeapon", 0) != 0)
            c.push_back("UI_GFxHud_p.TnWeapon" + st);
    }
    wchar_t up[128] = {};
    int upk = 0;
    if (cls) for (int i = 0; cls[i] && upk < 62; i++) up[upk++] = towupper(cls[i]);
    if (upk < 126) up[upk++] = L' ';
    if (lbl) for (int i = 0; lbl[i] && upk < 127; i++) up[upk++] = towupper(lbl[i]);
    up[upk] = 0;
    if (wcsstr(up, L"PLANE") || wcsstr(up, L"JET") || wcsstr(up, L"VEHICLE")) {
        if (wcsstr(up, L"HOMING")) {
            c.push_back("UI_GFxHud_p.TnWeaponHomingRocketVehicle");
            c.push_back("UI_GFxHud_p.TnWeaponRocketVehicle");
            c.push_back("UI_GFxHud_p.TnWeaponRocketLauncher");
        } else if (wcsstr(up, L"ROCKET") || wcsstr(up, L"MISSILE")) {
            c.push_back("UI_GFxHud_p.TnWeaponRocketVehicle");
            c.push_back("UI_GFxHud_p.TnWeaponHomingRocketVehicle");
            c.push_back("UI_GFxHud_p.TnWeaponRocketLauncher");
        } else if (wcsstr(up, L"TANK") || wcsstr(up, L"CANNON")) {
            c.push_back("UI_GFxHud_p.TnWeaponTankCannon");
            c.push_back("UI_GFxHud_p.TnWeaponPlasmaCannon");
        } else {
            c.push_back("UI_GFxHud_p.TnWeaponAssaultRifleVehicle");
            c.push_back("UI_GFxHud_p.death_AssaultRifleVehicle");
        }
    } else if (wcsstr(up, L"SNIPER") || wcsstr(up, L"NULL") || wcsstr(up, L"ELIMINATOR")) {
        c.push_back("UI_GFxHud_p.TnWeaponSniperRifle"); c.push_back("UI_GFxHud_p.death_SniperRifle");
    } else if (wcsstr(up, L"EMP")) {
        c.push_back("UI_GFxHud_p.TnWeaponEmpShotgun"); c.push_back("UI_GFxHud_p.TnWeaponShotgun");
    } else if (wcsstr(up, L"SHOTGUN") || wcsstr(up, L"SCATTER")) {
        c.push_back("UI_GFxHud_p.TnWeaponShotgun"); c.push_back("UI_GFxHud_p.death_Shotgun");
    } else if (wcsstr(up, L"BAZOOKA")) {
        c.push_back("UI_GFxHud_p.TnWeaponBazooka"); c.push_back("UI_GFxHud_p.TnWeaponRocketLauncher");
    } else if (wcsstr(up, L"ROCKET") || wcsstr(up, L"THERMO") || wcsstr(up, L"MISSILE")) {
        c.push_back("UI_GFxHud_p.TnWeaponRocketLauncher"); c.push_back("UI_GFxHud_p.TnWeaponBazooka");
    } else if (wcsstr(up, L"GRENADE")) {
        c.push_back("UI_GFxHud_p.TnWeaponGrenadeLauncher");
    } else if (wcsstr(up, L"BURST") || wcsstr(up, L"SUB")) {
        c.push_back("UI_GFxHud_p.TnWeaponBurstRifle");
    } else if (wcsstr(up, L"SCRAP") || wcsstr(up, L"X12") || wcsstr(up, L"GATLING") || wcsstr(up, L"HEAVYMG") || wcsstr(up, L"CHAIN")) {
        c.push_back("UI_GFxHud_p.TnWeaponHeavyMG");
    } else if (wcsstr(up, L"PISTOL")) {
        c.push_back("UI_GFxHud_p.TnWeaponHeavyPistol");
    } else if (wcsstr(up, L"REPAIR") || wcsstr(up, L"HEAL") || wcsstr(up, L"RAY")) {
        c.push_back("UI_GFxHud_p.TnWeaponRepairRay");
    } else if (wcsstr(up, L"PLASMA") || wcsstr(up, L"FUSION") || wcsstr(up, L"CANNON") || wcsstr(up, L"MAGMA")) {
        c.push_back("UI_GFxHud_p.TnWeaponPlasmaCannon");
    } else if (wcsstr(up, L"ION")) {
        c.push_back("UI_GFxHud_p.TnWeaponIonBlaster"); c.push_back("UI_GFxHud_p.TnWeaponAssaultRifle");
    } else {
        c.push_back("UI_GFxHud_p.TnWeaponAssaultRifle"); c.push_back("UI_GFxHud_p.TnWeaponIonBlaster");
    }
    return c;
}

static std::vector<std::string> ResolveGrenadeIconCandidates(const wchar_t* cls, const wchar_t* name, bool isMine)
{
    std::vector<std::string> c;
    wchar_t up[96] = {};
    int k = 0;
    if (cls) for (int i = 0; cls[i] && k < 46; i++) up[k++] = towupper(cls[i]);
    if (k < 47) up[k++] = L' ';
    if (name) for (int i = 0; name[i] && k < 95; i++) up[k++] = towupper(name[i]);
    up[k] = 0;
    if (isMine || wcsstr(up, L"MINE") || wcsstr(up, L"PROXIM")) {
        c.push_back("UI_GFxHud_p.GrenadeIconKMine");
    } else if (wcsstr(up, L"FLASH") || wcsstr(up, L"STUN") || wcsstr(up, L"SHOCK") || wcsstr(up, L"EMP")) {
        c.push_back("UI_GFxHud_p.GrenadeIconFlashbang");
    } else if (wcsstr(up, L"HEAL") || wcsstr(up, L"REPAIR") || wcsstr(up, L"MED")) {
        c.push_back("UI_GFxHud_p.GrenadeIconHeal");
    } else {
        c.push_back("UI_GFxHud_p.GrenadeIconFrag");
    }
    c.push_back("UI_GFxHud_p.GrenadeIconFrag");
    return c;
}

static void SampleGameIconBilinear(const GameIconBitmap& ic, float u, float v, float& r, float& g, float& b, float& a)
{
    if (ic.w <= 0 || ic.h <= 0 || ic.rgba.empty() || u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) {
        r = g = b = a = 0.0f;
        return;
    }
    const float fx = ic.bx0 + u * (float)(ic.bx1 - ic.bx0);
    const float fy = ic.by0 + v * (float)(ic.by1 - ic.by0);
    int x0 = std::max(0, std::min(ic.w - 1, (int)floorf(fx)));
    int y0 = std::max(0, std::min(ic.h - 1, (int)floorf(fy)));
    int x1 = std::min(ic.w - 1, x0 + 1);
    int y1 = std::min(ic.h - 1, y0 + 1);
    float tx = fx - x0, ty = fy - y0;
    auto px = [&](int pxX, int pxY, int shift) -> float {
        return ((ic.rgba[(size_t)pxY * ic.w + pxX] >> shift) & 255u) * (1.0f / 255.0f);
    };
    auto bilerp = [&](int shift) -> float {
        float c00 = px(x0, y0, shift), c10 = px(x1, y0, shift);
        float c01 = px(x0, y1, shift), c11 = px(x1, y1, shift);
        return (c00 * (1.0f - tx) + c10 * tx) * (1.0f - ty) + (c01 * (1.0f - tx) + c11 * tx) * ty;
    };
    r = bilerp(0); g = bilerp(8); b = bilerp(16); a = bilerp(24);
}

void VRUpdateGameIcons()
{
    static DWORD s_scanAt = 0;
    DWORD now = GetTickCount();
    if (now - s_scanAt > 500u) {
        s_scanAt = now;
        WeaponList wl;
        WeaponsGetList(wl);
        for (int i = 0; i < wl.count; i++)
            EnqueueGameIconNames(ResolveWeaponIconCandidates(i, wl.cls[i], wl.name[i]));
        int gc = 0; wchar_t gn[40] = {}, gcls[48] = {}; bool gm = false;
        if (GrenadesGetInfo(gc, gn, gm, gcls))
            EnqueueGameIconNames(ResolveGrenadeIconCandidates(gcls, gn, gm));
    }
    static uintptr_t s_tex2dCls = 0;
    if (!s_tex2dCls) s_tex2dCls = FindObject("Engine.Texture2D");
    for (int step = 0; step < 2; step++) {
        std::string nm;
        {
            std::lock_guard<std::mutex> g(g_gameIconMtx);
            while (!g_gameIconPending.empty()) {
                std::string cand = g_gameIconPending.front();
                g_gameIconPending.erase(g_gameIconPending.begin());
                if (g_gameIconCache.count(cand)) continue;
                auto itM = g_gameIconMissAt.find(cand);
                if (itM != g_gameIconMissAt.end() && now - itM->second < 3000u) continue;
                nm = cand;
                break;
            }
        }
        if (nm.empty()) break;
        uintptr_t texObj = s_tex2dCls ? FindObject(nm.c_str(), s_tex2dCls) : 0;
        if (!texObj) texObj = FindObject(nm.c_str());
        int w = 0, h = 0;
        std::vector<uint32_t> rgba;
        if (texObj && GameTexturePixels(texObj, rgba, w, h) && w > 0 && h > 0 && rgba.size() >= (size_t)w * h) {
            int bx0 = w, by0 = h, bx1 = -1, by1 = -1;
            for (int y = 0; y < h; y++) {
                for (int x = 0; x < w; x++) {
                    if ((rgba[(size_t)y * w + x] >> 24) > 16u) {
                        if (x < bx0) bx0 = x; if (x > bx1) bx1 = x;
                        if (y < by0) by0 = y; if (y > by1) by1 = y;
                    }
                }
            }
            if (bx1 >= bx0 && by1 >= by0) {
                GameIconBitmap ic;
                ic.w = w; ic.h = h;
                ic.bx0 = bx0; ic.by0 = by0; ic.bx1 = bx1; ic.by1 = by1;
                ic.rgba = std::move(rgba);
                {
                    std::lock_guard<std::mutex> g(g_gameIconMtx);
                    g_gameIconCache[nm] = std::move(ic);
                    g_gameIconRev.fetch_add(1, std::memory_order_relaxed);
                }
                Log("vr: loaded game icon %s (%dx%d bbox=%d,%d-%d,%d)", nm.c_str(), w, h, bx0, by0, bx1, by1);
                continue;
            }
        }
        std::lock_guard<std::mutex> g(g_gameIconMtx);
        g_gameIconMissAt[nm] = now ? now : 1;
    }
}

struct Wheel {
    bool open = false;
    int hand = 1;
    XrVector3f center = {}, right = {}, up = {};
    XrQuaternionf orient = { 0, 0, 0, 1 };
    int count = 0, hot = -1, current = -1;
    int item[10] = {};                       // weapon list index per slot, or one of the kItem values
    wchar_t label[10][40] = {};
    wchar_t cls[10][48] = {};
    bool dirty = true;
    int presses = 0, pressPhase = 0;         // queued "next weapon" button presses
};
enum { kItemMelee = -1, kItemNext = -2, kItemEmpty = -3 };
static Wheel g_wheel;
static Chain g_wheelChain;
static bool WheelIsOpen() { return g_wheel.open; }
static const UINT kWheelPx = 384;
// The mod's own text: Russian or English ([General] Language, the menu's first item)
static const wchar_t* Tr(const wchar_t* ru, const wchar_t* en) { return g_cfg.english ? en : ru; }
static const wchar_t kLabelNext[] = L"\x0421\x043B\x0435\x0434. \x043E\x0440\x0443\x0436\x0438\x0435";     // "След. оружие"
static const wchar_t kLabelEmpty[] = L"\x041F\x0443\x0441\x0442\x0430\x044F \x0440\x0443\x043A\x0430";    // "Пустая рука"

static void WheelAdd(Wheel& w, int item, const wchar_t* label, const wchar_t* cls = L"")
{
    if (w.count >= 10) return;
    w.item[w.count] = item;
    wcscpy_s(w.label[w.count], label ? label : L"");
    wcsncpy_s(w.cls[w.count], cls ? cls : L"", _TRUNCATE);
    w.count++;
}

static void WheelOpen(XrTime t, int handIndex)
{
    XrPosef hand, head;
    if (!LocateHand(xr.gripSpace[handIndex], t, hand) || !xr.viewSpace || !LocateHand(xr.viewSpace, t, head)) return;
    Wheel& w = g_wheel;
    w.count = 0;
    w.current = -1;
    int melee = WeaponsMeleeHand();
    const bool vehicle = IKPawnIsVehicle();
    if (handIndex == 1) {
        WeaponList wl;
        WeaponsGetList(wl);
        const int maxWep = vehicle ? 4 : (g_cfg.holoWeaponSelect ? 2 : 8);
        for (int i = 0; i < wl.count && w.count < maxWep; i++) {
            if (i == wl.current && (vehicle || (melee != 1 && VRGunHand() == 1))) w.current = w.count;
            WheelAdd(w, i, wl.name[i], wl.cls[i]);
        }
        if (vehicle) {
            if (w.count <= 1) WheelAdd(w, kItemNext, Tr(L"\x0421\x043C\x0435\x043D\x0438\x0442\x044C \x043E\x0440\x0443\x0436\x0438\x0435", L"Switch weapon"));
        } else {
            if (!wl.count) WheelAdd(w, kItemNext, Tr(kLabelNext, L"Next weapon"));   // inventory unknown: still offer "next weapon"
            if (!g_cfg.holoWeaponSelect) {
                if (VRGunHand() != 1) w.current = w.count;
                WheelAdd(w, kItemEmpty, L"");   // classic ring keeps explicit empty sector without "Empty hand" label
            }
        }
    } else {
        if (VRGunHand() != 0) w.current = w.count;
        WheelAdd(w, kItemEmpty, L"");
    }
    // the ring faces the head, upright
    w.center = hand.position;
    XrVector3f f = { head.position.x - hand.position.x, head.position.y - hand.position.y, head.position.z - hand.position.z };
    float l = sqrtf(f.x * f.x + f.y * f.y + f.z * f.z);
    f = l > 0.05f ? XrVector3f{ f.x / l, f.y / l, f.z / l } : XrVector3f{ 0, 0, 1 };
    XrVector3f r = { f.z, 0.0f, -f.x };   // up(0,1,0) x f
    float lr = sqrtf(r.x * r.x + r.z * r.z);
    if (lr < 1e-3f) return;
    r = { r.x / lr, 0.0f, r.z / lr };
    XrVector3f u = { f.y * r.z - f.z * r.y, f.z * r.x - f.x * r.z, f.x * r.y - f.y * r.x };
    w.right = r; w.up = u;
    w.orient = BasisToQuat(r, u, f);
    w.hand = handIndex;
    w.hot = -1;
    w.dirty = true;
    w.open = true;
    VRHaptic(handIndex, 0.3f, 0.03f);
    VRSound(kSndReveal);
}

static void WheelChoose()
{
    Wheel& w = g_wheel;
    g_wristEmptyRight.store(false, std::memory_order_relaxed);
    const bool vehicle = IKPawnIsVehicle();
    if (w.hot < 0 || w.hot >= w.count) {
        // Holo-arc mode on foot: releasing B in empty space (outside the 2 weapon sectors) holsters into an empty hand,
        // and drops a ripped heavy turret onto the ground so double-jump & transform become available again.
        if (!vehicle && g_cfg.holoWeaponSelect && w.hand == 1) {
            if (WeaponsOnTurret()) {
                xr.exitPulse = 10;
                Log("vr: holo weapon arc -> empty space: off the turret");
            } else if (WeaponsCarryingTurret()) {
                w.presses = 1;
                Log("vr: holo weapon arc -> empty space: dropping carried turret");
            }
            if (WeaponsMeleeHand() == 1) WeaponsSetMeleeHand(-1);
            if (g_gunHand == 1) g_rightEmpty = true;
            xr.twoHand = false;
            Log("vr: holo weapon arc (right hand) -> empty space (empty hand)");
            VRHaptic(w.hand, 0.45f, 0.04f);
            VRSound(kSndBack);
        }
        return;
    }
    int item = w.item[w.hot];
    if (vehicle) {
        if (item == kItemNext) w.presses = 1;
        else if (item >= 0) WeaponsSelect(item);
        VRHaptic(w.hand, 0.6f, 0.05f);
        VRSound(kSndTake);
        Log("vr: vehicle weapon wheel -> slot %d (item %d)", w.hot, item);
        return;
    }
    int melee = WeaponsMeleeHand();
    // on a mounted turret the empty hand gets off it (the game's use button);
    // carrying a ripped heavy turret: switching to Empty Hand or Melee must drop it (same as switching guns)
    if (item == kItemEmpty && WeaponsOnTurret()) {
        xr.exitPulse = 10;
        Log("vr: weapon wheel -> empty hand: off the turret");
    }
    if ((item == kItemEmpty || item == kItemMelee) && WeaponsCarryingTurret()) {
        w.presses = 1;
        Log("vr: weapon wheel -> %s: dropping carried turret", item == kItemMelee ? "melee" : "empty hand");
    }
    // the gun is in one hand at a time: taken into the other, it leaves the first (mirrored); a left hand that gives it
    // up (melee weapon, empty) hands it back to the right
    if (item == kItemMelee) {
        WeaponsSetMeleeHand(w.hand);
        if (w.hand == 1) g_rightEmpty = false;
        else if (g_gunHand == 0) g_gunHand = 1;
    } else if (item == kItemEmpty) {
        if (melee == w.hand) WeaponsSetMeleeHand(-1);
        if (w.hand == 1) { if (g_gunHand == 1) g_rightEmpty = true; }
        else if (g_gunHand == 0) g_gunHand = 1;
    } else {
        g_rightEmpty = false;
        g_gunHand = w.hand;
        if (melee == w.hand) WeaponsSetMeleeHand(-1);
        if (item == kItemNext) w.presses = 1;
        else WeaponsSelect(item);
    }
    xr.twoHand = false;   // (whatever was chosen: the hands take it up anew)
    Log("vr: %s (%s hand) -> slot %d (item %d)", g_cfg.holoWeaponSelect ? "holo weapon arc" : "weapon wheel",
        w.hand ? "right" : "left", w.hot, item);
    VRHaptic(w.hand, 0.6f, 0.05f);
    VRSound(kSndTake);
}

static volatile int g_dbgWheelHand = -2, g_dbgWheelHot = -1;   // debug "wheel <hand> <slot>" (hand -1 = choose)
void VRDebugWheel(int hand, int hot) { g_dbgWheelHot = hot; g_dbgWheelHand = hand; }

// The right stick pushed well up (1) or down (-1), not sideways (that turns); once held, it lets go only near the
// middle.
static int StickVertical(XrVector2f s, int was)
{
    float ax = fabsf(s.x), ay = fabsf(s.y);
    if (was && s.y * was > 0.4f && ay > ax) return was;
    if (ay > 0.7f && ay > ax * 1.5f) return s.y > 0 ? 1 : -1;
    return 0;
}

// The right stick flicked up (dir 1) = the previous weapon of the list, down (-1) = the next one; an empty right hand
// (or the melee weapon in it) takes its gun back first. Inventory unknown or vehicle form: the game's "next weapon".
static void WheelStepWeapon(int dir, bool vehicle)
{
    Wheel& w = g_wheel;
    xr.twoHand = false;
    VRHaptic(1, 0.6f, 0.05f);
    if (vehicle) { w.presses = 1; Log("vr: right stick -> next vehicle weapon"); return; }
    bool back = false;
    if (WeaponsMeleeHand() == 1) { WeaponsSetMeleeHand(-1); back = true; }
    if (g_gunHand == 1 && g_rightEmpty) { g_rightEmpty = false; back = true; }
    if (back) { Log("vr: right stick -> the gun back in the right hand"); return; }
    WeaponList wl;
    WeaponsGetList(wl);
    if (wl.count < 2 || wl.current < 0) {
        w.presses = 1;
        Log("vr: right stick %s -> next weapon (list unknown)", dir > 0 ? "up" : "down");
        return;
    }
    int i = (wl.current + (dir > 0 ? wl.count - 1 : 1)) % wl.count;
    g_gunHand = 1;
    WeaponsSelect(i);
    Log("vr: right stick %s -> weapon %d of %d", dir > 0 ? "up" : "down", i, wl.count);
}

// grip[h]: squeeze of each hand; a hand whose grip holds the weapon's front (two-handed) does not open a wheel.
static void UpdateWeaponWheel(XINPUT_GAMEPAD& p, const float grip[2], DWORD now)
{
    Wheel& w = g_wheel;
    XrTime t = g_lastDisplayTime.load();
    if (g_setup.active) {   // the grips set up the gun there
        w.open = false;
        xr.gripAt[0] = xr.gripAt[1] = 0;
        xr.stickDir = 0;
        xr.bAt = 0;
        xr.bHeld = false;
        return;
    }
    bool debug = g_dbgWheelHand != -2;
    if (g_dbgWheelHand >= 0) {
        if (!w.open && t) WheelOpen(t, g_dbgWheelHand);
        if (w.open && w.hot != g_dbgWheelHot) { w.hot = g_dbgWheelHot; w.dirty = true; }
    } else if (g_dbgWheelHand == -1) {
        if (w.open) WheelChoose();
        w.open = false;
        g_dbgWheelHand = -2;
    }
    // The wheel is on B held (not the grips: grabbing things kept opening it; not the stick clicks: they wear the
    // sticks; the right stick held down was tried - in the headset it never stayed down long enough): B held 0.35 s
    // opens the right hand's wheel, let go to take the slot under the hand; a short B is the main ability (RB),
    // sent when it is let go. In vehicle form B held switches the vehicle's weapon (the game's "next weapon").
    bool vehicle = IKPawnIsVehicle();
    if (!debug) {
        if (GetBool(xr.btn[kB])) {
            if (!xr.bAt) xr.bAt = now;
            if (now - xr.bAt > 350 && !xr.bHeld) {
                xr.bHeld = true;
                if (!w.open && t) WheelOpen(t, 1);
                if (g_cfg.logFps) Log("vr: B held -> %s weapon wheel", vehicle ? "vehicle" : "robot");
            }
        } else if (xr.bAt) {
            if (w.open && w.hand == 1) WheelChoose();
            else if (!xr.bHeld) { xr.bPulse = 8; if (g_cfg.logFps) Log("vr: B tapped -> main ability"); }
            if (w.open && w.hand == 1) w.open = false;
            xr.bAt = 0;
            xr.bHeld = false;
        }
        // the right stick flicked up / down: previous / next weapon ONLY when StickCrouch is off or non-jet vehicle form
        const bool jetNow = vehicle && IKVehicleIsJet();
        if ((!g_cfg.stickCrouch || vehicle) && !jetNow) {
            int dir = StickVertical(GetStick(xr.stick[1]), xr.stickDir);
            if (dir != xr.stickDir) {
                xr.stickDir = dir;
                if (dir && !w.open) WheelStepWeapon(dir, vehicle);
            }
        } else {
            xr.stickDir = 0;
        }
    }
    (void)grip;
    if (w.open && t && !debug) {
        XrPosef hand;
        if (LocateHand(xr.gripSpace[w.hand], t, hand)) {
            XrVector3f d = { hand.position.x - w.center.x, hand.position.y - w.center.y, hand.position.z - w.center.z };
            float x = d.x * w.right.x + d.y * w.right.y + d.z * w.right.z, y = d.x * w.up.x + d.y * w.up.y + d.z * w.up.z;
            int hot = -1;
            if (g_cfg.holoWeaponSelect && w.count > 0) {
                // Curved fan-arc selector above hand: [-74 deg .. +74 deg] across w.count sectors
                float ry = y - 0.01f;
                if (sqrtf(x * x + ry * ry) > g_cfg.wheelSize * 0.11f) {
                    float deg = atan2f(x, ry) * 57.2957795f;
                    if (deg >= -88.0f && deg <= 88.0f) {
                        float u = std::max(0.0f, std::min(0.9999f, (deg + 74.0f) / 148.0f));
                        hot = (int)(u * w.count);
                    }
                }
            } else if (sqrtf(x * x + y * y) > g_cfg.wheelSize * 0.12f && w.count) {
                // slot 0 at the top, then clockwise
                float a = atan2f(x, y);
                if (a < 0) a += 6.2831853f;
                hot = (int)floorf(a / (6.2831853f / w.count) + 0.5f) % w.count;
            }
            if (hot != w.hot) {
                w.hot = hot; w.dirty = true;
                if (hot >= 0) { VRHaptic(w.hand, 0.15f, 0.02f); VRSound(kSndHover); }
            }
        }
    }
    // weapon switches: the game's "next weapon" button, pressed and released
    if (WeaponsWantPress(false)) w.presses++;
    if (w.presses > 0) {
        if (w.pressPhase < 6) p.wButtons |= XINPUT_GAMEPAD_Y;
        if (++w.pressPhase >= 14) { w.pressPhase = 0; w.presses--; }
    } else {
        w.pressPhase = 0;
    }
}

// Draws the ring in the look of the game's own interface: dark see-through panels with thin cyan edges, the
// choice under the hand lit in the game's orange (its menus' highlight, #FF9333), the weapon in hand in cyan,
// names in capitals in a square condensed face. GDI into a bitmap twice the size (no anti-aliasing of its own),
// then halved into the swapchain image: smooth edges in the headset.
static bool DrawWheel()
{
    Wheel& w = g_wheel;
    const UINT S = kWheelPx, K = 2, B = S * K;
    if (!g_wheelChain.sc && !CreateChain(g_wheelChain, S, S)) return false;
    static std::vector<uint32_t> px;
    if (w.dirty || px.empty()) {
        BITMAPINFO bi = {};
        bi.bmiHeader = { sizeof(BITMAPINFOHEADER), (LONG)B, -(LONG)B, 1, 32, BI_RGB };
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp) { DeleteDC(dc); return false; }
        HGDIOBJ oldBmp = SelectObject(dc, bmp);
        const COLORREF kKey = RGB(255, 0, 255);   // background: left transparent
        const COLORREF kPanel = RGB(10, 22, 28), kCurrent = RGB(18, 62, 76), kHot = RGB(255, 147, 51);
        const COLORREF kEdge = RGB(64, 186, 222), kHotEdge = RGB(255, 214, 150), kText = RGB(150, 222, 245), kHotText = RGB(26, 16, 6);
        {
            HBRUSH key = CreateSolidBrush(kKey);
            RECT all = { 0, 0, (LONG)B, (LONG)B };
            FillRect(dc, &all, key);
            DeleteObject(key);
        }
        float c = B / 2.0f, R = B / 2.0f - 2.0f * K;
        float rIn = R * 0.36f, rOut = R - 1.0f * K;
        auto pt = [&](float a, float r) { return POINT{ (LONG)lroundf(c + sinf(a) * r), (LONG)lroundf(c - cosf(a) * r) }; };
        int n = std::max(w.count, 1);
        float step = 6.2831853f / n, gap = std::min(0.05f, step * 0.08f);
        HPEN edge = CreatePen(PS_SOLID, 2 * K, kEdge), hotEdge = CreatePen(PS_SOLID, 3 * K, kHotEdge);
        HBRUSH panel = CreateSolidBrush(kPanel), current = CreateSolidBrush(kCurrent), hot = CreateSolidBrush(kHot);
        HGDIOBJ oldPen = SelectObject(dc, edge), oldBrush = SelectObject(dc, panel);
        // the slots: ring segments with gaps between them
        for (int i = 0; i < w.count; i++) {
            float a0 = i * step - step / 2 + gap, a1 = i * step + step / 2 - gap;
            POINT p[48];
            int m = 0;
            const int arc = 20;
            for (int k = 0; k <= arc; k++) p[m++] = pt(a0 + (a1 - a0) * k / arc, rOut);
            for (int k = arc; k >= 0; k--) p[m++] = pt(a0 + (a1 - a0) * k / arc, rIn);
            SelectObject(dc, i == w.hot ? hot : i == w.current ? current : panel);
            SelectObject(dc, i == w.hot ? hotEdge : edge);
            Polygon(dc, p, m);
        }
        // the middle: an octagon with the name of the choice under the hand (or of the weapon in hand)
        {
            POINT p[8];
            float r0 = R * 0.29f;
            for (int k = 0; k < 8; k++) p[k] = pt(6.2831853f * (k + 0.5f) / 8, r0);
            SelectObject(dc, panel);
            SelectObject(dc, edge);
            Polygon(dc, p, 8);
        }
        HFONT font = CreateFontW(-(int)(B / 15), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0,
                                 L"Bahnschrift SemiBold Condensed");
        HFONT smallFont = CreateFontW(-(int)(B / 19), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0,
                                  L"Bahnschrift SemiBold Condensed");
        HGDIOBJ oldFont = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        auto upper = [](const wchar_t* s, wchar_t* out, size_t n) { wcsncpy_s(out, n, s, _TRUNCATE); CharUpperW(out); };
        auto text = [&](const wchar_t* s, POINT q, int hw, COLORREF col) {
            wchar_t u[48];
            upper(s, u, 48);
            RECT m = { q.x - hw, 0, q.x + hw, 0 };
            DrawTextW(dc, u, -1, &m, DT_CENTER | DT_WORDBREAK | DT_CALCRECT);
            int th = m.bottom - m.top;
            RECT rc = { q.x - hw, q.y - th / 2, q.x + hw, q.y - th / 2 + th };
            SetTextColor(dc, col);
            DrawTextW(dc, u, -1, &rc, DT_CENTER | DT_WORDBREAK);
        };
        for (int i = 0; i < w.count; i++) {
            float mid = (rIn + rOut) / 2;
            int hw = (int)std::min(R * 0.30f, mid * 2.0f * sinf(step / 2 - gap) * 0.45f + R * 0.05f);
            text(w.label[i], pt(i * step, mid), hw, i == w.hot ? kHotText : kText);
        }
        int centerItem = w.hot >= 0 ? w.hot : w.current;
        if (centerItem >= 0 && centerItem < w.count) {
            SelectObject(dc, smallFont);
            text(w.label[centerItem], POINT{ (LONG)c, (LONG)c }, (int)(R * 0.24f), w.hot >= 0 ? kHot : kText);
        }
        GdiFlush();
        // halve: covered sub-pixels give the alpha (panels slightly see-through), their colours the colour
        const uint32_t* src = (const uint32_t*)bits;
        bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        const uint32_t key = 0xFF00FF;
        px.assign(S * S, 0);
        for (UINT y = 0; y < S; y++)
            for (UINT x = 0; x < S; x++) {
                uint32_t r = 0, g = 0, b = 0, cov = 0;
                for (UINT sy = 0; sy < K; sy++)
                    for (UINT sx = 0; sx < K; sx++) {
                        uint32_t v = src[(y * K + sy) * B + x * K + sx] & 0xFFFFFF;
                        if (v == key) continue;
                        b += v & 0xFF; g += (v >> 8) & 0xFF; r += (v >> 16) & 0xFF; cov++;
                    }
                if (!cov) continue;
                float a = 0.9f * cov / (K * K);
                r = (uint32_t)(r / cov * a); g = (uint32_t)(g / cov * a); b = (uint32_t)(b / cov * a);   // premultiplied
                px[y * S + x] = (rgba ? (r | (g << 8) | (b << 16)) : (b | (g << 8) | (r << 16))) | ((uint32_t)(255 * a) << 24);
            }
        SelectObject(dc, oldFont); DeleteObject(font); DeleteObject(smallFont);
        SelectObject(dc, oldPen); SelectObject(dc, oldBrush);
        DeleteObject(edge); DeleteObject(hotEdge); DeleteObject(panel); DeleteObject(current); DeleteObject(hot);
        SelectObject(dc, oldBmp); DeleteObject(bmp); DeleteDC(dc);
        w.dirty = false;
    }    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrAcquireSwapchainImage(g_wheelChain.sc, &ai, &idx))) return false;
    xrWaitSwapchainImage(g_wheelChain.sc, &wi);
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    imm->UpdateSubresource(g_wheelChain.images[idx].texture, 0, nullptr, px.data(), S * 4, 0);
    imm->Release();
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(g_wheelChain.sc, &ri);
    return true;
}

// ---- Stage 5.2: Cybertronian Holo-Arc Weapon Selector with procedural SDF WFC weapon silhouettes ----
static Chain g_weapArcChain;
static const UINT kArcW = 512, kArcH = 320;

static bool WfcWeaponIsHeavy(const wchar_t* lbl)
{
    if (!lbl || !*lbl) return false;
    wchar_t up[64] = {};
    for (int i = 0; i < 63 && lbl[i]; i++) up[i] = towupper(lbl[i]);
    return wcsstr(up, L"ROCKET") || wcsstr(up, L"THERMO") || wcsstr(up, L"SNIPER") || wcsstr(up, L"NULL") ||
           wcsstr(up, L"CANNON") || wcsstr(up, L"PLASMA") || wcsstr(up, L"SCRAP") || wcsstr(up, L"GATLING") ||
           wcsstr(up, L"LAUNCHER") || wcsstr(up, L"FUSION") || wcsstr(up, L"MAGMA") || wcsstr(up, L"X12");
}

static int WfcWeaponIconKind(int item, const wchar_t* lbl)
{
    if (item == kItemEmpty) return 10;
    if (item == kItemMelee) return 9;
    if (!lbl) return 0;
    wchar_t up[64] = {};
    for (int i = 0; i < 63 && lbl[i]; i++) up[i] = towupper(lbl[i]);
    if (wcsstr(up, L"ROCKET") || wcsstr(up, L"THERMO") || wcsstr(up, L"MISSILE")) return 1;
    if (wcsstr(up, L"SNIPER") || wcsstr(up, L"NULL") || wcsstr(up, L"ELIMINATOR")) return 2;
    if (wcsstr(up, L"SHOTGUN") || wcsstr(up, L"SCATTER") || wcsstr(up, L"EMP")) return 3;
    if (wcsstr(up, L"SCRAP") || wcsstr(up, L"X12") || wcsstr(up, L"GATLING") || wcsstr(up, L"TURRET") || wcsstr(up, L"CHAIN")) return 4;
    if (wcsstr(up, L"CANNON") || wcsstr(up, L"PLASMA") || wcsstr(up, L"FUSION") || wcsstr(up, L"MAGMA") || wcsstr(up, L"LAUNCHER")) return 5;
    if (wcsstr(up, L"PISTOL") || wcsstr(up, L"ENERGON BATTLE")) return 6;
    if (wcsstr(up, L"REPAIR") || wcsstr(up, L"HEAL") || wcsstr(up, L"RAY")) return 7;
    return 0;   // Ion Blaster / Neutron Assault Rifle / Burst Rifle
}

static float WfcWeaponIconSdf(int kind, float rx, float ry)
{
    auto seg = [](float px, float py, float ax, float ay, float bx, float by, float r) {
        float dx = bx - ax, dy = by - ay;
        float l2 = dx * dx + dy * dy;
        float t = l2 > 1e-5f ? std::max(0.0f, std::min(1.0f, ((px - ax) * dx + (py - ay) * dy) / l2)) : 0.0f;
        return hypotf(px - (ax + dx * t), py - (ay + dy * t)) - r;
    };
    auto box = [](float px, float py, float cx, float cy, float hx, float hy) {
        return std::max(fabsf(px - cx) - hx, fabsf(py - cy) - hy);
    };
    switch (kind) {
    case 10: { // Empty open hand
        float palm = box(rx, ry, 0.0f, 10.0f, 12.0f, 12.0f);
        float f1 = seg(rx, ry, -10.0f, -2.0f, -12.0f, -23.0f, 3.0f);
        float f2 = seg(rx, ry, -3.5f, -3.0f, -4.0f, -28.0f, 3.1f);
        float f3 = seg(rx, ry,  3.5f, -3.0f,  4.0f, -27.0f, 3.1f);
        float f4 = seg(rx, ry, 10.0f, -1.0f, 12.5f, -21.0f, 2.9f);
        float th = seg(rx, ry, -11.0f, 11.0f, -23.0f,  1.0f, 3.3f);
        return std::min({ palm, f1, f2, f3, f4, th });
    }
    case 9: { // Energon Axe / Melee
        float shaft = seg(rx, ry, -22.0f, 22.0f, 18.0f, -18.0f, 3.2f);
        float head1 = seg(rx, ry, 4.0f, -22.0f, 22.0f, -4.0f, 7.5f);
        float head2 = seg(rx, ry, -4.0f, -14.0f, 14.0f, 4.0f, 4.5f);
        return std::min({ shaft, head1, head2 });
    }
    case 1: { // Thermo Rocket Launcher: bulky twin-tube launcher
        float body = box(rx, ry, -4.0f, -2.0f, 26.0f, 10.0f);
        float muz  = box(rx, ry, 25.0f, -2.0f, 7.0f, 12.5f);
        float grip = seg(rx, ry, -6.0f, 8.0f, -10.0f, 21.0f, 4.2f);
        return std::min({ body, muz, grip });
    }
    case 2: { // Null Ray / Sniper: sleek long barrel + scope
        float body  = box(rx, ry, -8.0f, 1.0f, 20.0f, 5.5f);
        float brl   = box(rx, ry, 18.0f, -1.0f, 18.0f, 2.5f);
        float scope = box(rx, ry, -2.0f, -11.0f, 11.0f, 3.5f);
        float grip  = seg(rx, ry, -14.0f, 6.0f, -18.0f, 18.0f, 3.2f);
        return std::min({ body, brl, scope, grip });
    }
    case 3: { // Scatter Blaster / Shotgun: wide aggressive twin-chamber barrel
        float body = box(rx, ry, -4.0f, 0.0f, 22.0f, 8.5f);
        float brl  = box(rx, ry, 20.0f, -2.0f, 10.0f, 6.5f);
        float grip = seg(rx, ry, -12.0f, 8.0f, -17.0f, 19.0f, 3.8f);
        return std::min({ body, brl, grip });
    }
    case 4: { // X12 Scrapmaker / Rotary Gatling
        float body = box(rx, ry, -14.0f, 0.0f, 14.0f, 11.0f);
        float b1   = box(rx, ry, 14.0f, -6.0f, 18.0f, 2.4f);
        float b2   = box(rx, ry, 14.0f,  0.0f, 18.0f, 2.4f);
        float b3   = box(rx, ry, 14.0f,  6.0f, 18.0f, 2.4f);
        float ring = box(rx, ry, 24.0f,  0.0f, 2.5f, 9.5f);
        return std::min({ body, b1, b2, b3, ring });
    }
    case 5: { // Plasma / Fusion Cannon
        float body = box(rx, ry, -4.0f, 0.0f, 21.0f, 10.0f);
        float core = hypotf(rx - 22.0f, ry) - 9.0f;
        float grip = seg(rx, ry, -10.0f, 10.0f, -14.0f, 21.0f, 3.8f);
        return std::min({ body, core, grip });
    }
    case 6: { // Energon Battle Pistol
        float slide = box(rx, ry, 2.0f, -6.0f, 17.0f, 6.5f);
        float grip  = seg(rx, ry, -8.0f, 0.0f, -13.0f, 18.0f, 4.5f);
        return std::min(slide, grip);
    }
    case 7: { // Energon Repair Ray (beam emitter + cross)
        float body = box(rx, ry, -6.0f, 0.0f, 18.0f, 7.5f);
        float hBar = box(rx, ry, 20.0f, 0.0f, 9.0f, 2.8f);
        float vBar = box(rx, ry, 20.0f, 0.0f, 2.8f, 9.0f);
        return std::min({ body, hBar, vBar });
    }
    default: { // Ion Blaster / Neutron Assault Rifle
        float body = box(rx, ry, -4.0f, 0.0f, 21.0f, 7.0f);
        float brl  = box(rx, ry, 22.0f, -2.0f, 10.0f, 3.5f);
        float rail = box(rx, ry, -2.0f, -9.5f, 12.0f, 2.4f);
        float grip = seg(rx, ry, -10.0f, 7.0f, -14.0f, 19.0f, 3.6f);
        return std::min({ body, brl, rail, grip });
    }
    }
}

static bool DrawHoloArcWheel()
{
    Wheel& w = g_wheel;
    const int W = (int)kArcW, H = (int)kArcH;
    const int n = std::max(1, std::min(w.count, 8));
    static int s_lastN = -1, s_lastHot = -99, s_lastCur = -99;
    static uint64_t s_lastHash = 0;
    static uint32_t s_lastIconRev = 0;
    const uint32_t iconRev = g_gameIconRev.load(std::memory_order_relaxed);
    uint64_t hash = 14695981039346656037ULL;
    for (int i = 0; i < n; ++i) {
        for (const wchar_t* p = w.label[i]; *p; ++p) { hash ^= (uint64_t)*p; hash *= 1099511628211ULL; }
        for (const wchar_t* p = w.cls[i]; *p; ++p) { hash ^= (uint64_t)*p; hash *= 1099511628211ULL; }
        hash ^= (uint64_t)(w.item[i] + 17) * 1315423911ULL;
    }
    if (g_weapArcChain.sc && !w.dirty && n == s_lastN && w.hot == s_lastHot && w.current == s_lastCur &&
        hash == s_lastHash && iconRev == s_lastIconRev)
        return true;
    s_lastN = n; s_lastHot = w.hot; s_lastCur = w.current; s_lastHash = hash; s_lastIconRev = iconRev;

    const float cx = W * 0.5f, cy = 258.0f;
    const float rIn = 104.0f, rOut = 228.0f;
    const float spanDeg = 148.0f, startDeg = -74.0f, gapDeg = std::min(2.6f, spanDeg / (n * 6.0f));
    const float sectorDeg = spanDeg / (float)n;
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); };

    struct ArcLutPx { int idx; uint16_t x, y; float r, angDeg; };
    static std::vector<ArcLutPx> s_lut;
    if (s_lut.empty()) {
        s_lut.reserve(60000);
        for (int y = 0; y < H; y++) {
            const float dy = cy - (y + 0.5f);
            for (int x = 0; x < W; x++) {
                const float dx = (x + 0.5f) - cx;
                const float r = sqrtf(dx * dx + dy * dy);
                if (r < rIn - 10.0f || r > rOut + 10.0f) continue;
                const float angDeg = atan2f(dx, dy) * 57.2957795f;
                if (angDeg >= startDeg - 6.0f && angDeg <= -startDeg + 6.0f)
                    s_lut.push_back({ y * W + x, (uint16_t)x, (uint16_t)y, r, angDeg });
            }
        }
    }

    static std::vector<float> bR, bG, bB, bA;
    bR.assign((size_t)W * H, 0.0f); bG.assign((size_t)W * H, 0.0f);
    bB.assign((size_t)W * H, 0.0f); bA.assign((size_t)W * H, 0.0f);

    float secA0[8], secA1[8];
    for (int i = 0; i < n; ++i) {
        secA0[i] = startDeg + i * sectorDeg + (i > 0 ? gapDeg * 0.5f : 0.0f);
        secA1[i] = startDeg + (i + 1) * sectorDeg - (i + 1 < n ? gapDeg * 0.5f : 0.0f);
    }

    for (const ArcLutPx& lp : s_lut) {
        const float r = lp.r, angDeg = lp.angDeg;
        const float radK = 0.01745329f * std::max(r, rIn);
        const float drIn = rIn - r, drOut = r - rOut;
        int bestI = -1;
        float bestSd = 1e9f;
        for (int i = 0; i < n; i++) {
            const float da0 = (secA0[i] - angDeg) * radK;
            const float da1 = (angDeg - secA1[i]) * radK;
            const float sd = std::max({ drIn, drOut, da0, da1 });
            if (sd < bestSd) { bestSd = sd; bestI = i; }
        }
        if (bestI >= 0 && bestSd < 10.0f) {
            const bool act = (bestI == w.hot);
            const bool cur = (bestI == w.current);
            const bool heavy = WfcWeaponIsHeavy(w.label[bestI]);
            const bool empty = (w.item[bestI] == kItemEmpty);
            const float cr = empty ? 0.35f : (heavy ? 1.0f : 0.14f);
            const float cg = empty ? 0.78f : (heavy ? 0.68f : 0.74f);
            const float cb = empty ? 0.82f : (heavy ? 0.12f : 1.0f);
            const float lr = act ? 1.0f : (cur ? 0.80f : (heavy ? 1.0f : 0.42f));
            const float lg = act ? 0.88f : (cur ? 0.96f : (heavy ? 0.84f : 0.90f));
            const float lb = act ? 0.55f : (cur ? 1.00f : (heavy ? 0.30f : 1.0f));
            float R = 0, G = 0, B = 0, A = 0;
            if (bestSd < 0.0f) {
                const float rf = clamp01((r - rIn) / (rOut - rIn));
                const float edgeBoost = expf(bestSd / 14.0f) * (act ? 0.34f : cur ? 0.28f : 0.20f);
                const float scan = (lp.y & 2) ? 0.90f : 1.0f;
                const float fa = ((act ? 0.48f : cur ? 0.34f : 0.24f) + 0.16f * rf + edgeBoost) * scan;
                R = cr * fa; G = cg * fa; B = cb * fa; A = fa;
            }
            const float rim = clamp01((act ? 2.8f : cur ? 2.4f : 2.0f) - fabsf(bestSd));
            const float glow = (act ? 0.68f : 0.38f) * expf(-fabsf(bestSd) / (act ? 4.8f : 3.6f));
            const float ba = clamp01(rim + glow * (1.0f - rim));
            R = std::min(1.0f, R + lr * ba); G = std::min(1.0f, G + lg * ba); B = std::min(1.0f, B + lb * ba);
            A = std::min(1.0f, A + ba * (1.0f - A));
            const int idx = lp.idx;
            bR[idx] = R; bG[idx] = G; bB[idx] = B; bA[idx] = A;
        }
    }

    // In-game weapon texture icons extracted directly from WFC UI_GFxHud_p inside each arc sector
    const float rMid = (rIn + rOut) * 0.5f;
    for (int i = 0; i < n; i++) {
        const float midRad = (startDeg + (i + 0.5f) * sectorDeg) * 0.01745329f;
        const float icx = cx + rMid * sinf(midRad);
        const float icy = cy - rMid * cosf(midRad);
        const bool act = (i == w.hot);
        const float tilt = midRad * 0.45f;
        const float ct = cosf(tilt), st = sinf(tilt);
        const float sc = (n <= 3 ? 1.15f : n <= 5 ? 0.90f : 0.74f) * (act ? 1.12f : 1.0f);
        GameIconBitmap ic;
        const bool hasGameTex = TryGetCachedGameIcon(ResolveWeaponIconCandidates(w.item[i], w.cls[i], w.label[i]), ic);
        if (hasGameTex) {
            const float bw = (float)std::max(1, ic.bx1 - ic.bx0 + 1);
            const float bh = (float)std::max(1, ic.by1 - ic.by0 + 1);
            const float maxW = 92.0f * sc, maxH = 54.0f * sc;
            const float fit = std::min(maxW / bw, maxH / bh);
            const float halfW = bw * fit * 0.5f;
            const float halfH = bh * fit * 0.5f;
            const float radBox = hypotf(halfW, halfH) + 2.0f;
            int x0 = std::max(0, (int)floorf(icx - radBox)), x1 = std::min(W - 1, (int)ceilf(icx + radBox));
            int y0 = std::max(0, (int)floorf(icy - radBox)), y1 = std::min(H - 1, (int)ceilf(icy + radBox));
            const float tintR = act ? 1.00f : 0.85f, tintG = act ? 0.96f : 0.97f, tintB = act ? 0.86f : 1.00f;
            for (int y = y0; y <= y1; y++) {
                for (int x = x0; x <= x1; x++) {
                    float lx = (x + 0.5f) - icx, ly = (y + 0.5f) - icy;
                    float rx = (lx * ct + ly * st);
                    float ry = (-lx * st + ly * ct);
                    float u = 0.5f + rx / (2.0f * halfW);
                    float v = 0.5f + ry / (2.0f * halfH);
                    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) continue;
                    float tr, tg, tb, ta;
                    SampleGameIconBilinear(ic, u, v, tr, tg, tb, ta);
                    if (ta < 0.04f) continue;
                    float lum = std::max(tr, std::max(tg, tb));
                    float cr = (0.35f * lum + 0.65f * tr) * tintR;
                    float cg = (0.35f * lum + 0.65f * tg) * tintG;
                    float cb = (0.35f * lum + 0.65f * tb) * tintB;
                    int idx = y * W + x;
                    bR[idx] = std::min(1.0f, bR[idx] * (1.0f - ta) + cr * ta);
                    bG[idx] = std::min(1.0f, bG[idx] * (1.0f - ta) + cg * ta);
                    bB[idx] = std::min(1.0f, bB[idx] * (1.0f - ta) + cb * ta);
                    bA[idx] = std::min(1.0f, bA[idx] + ta * (1.0f - bA[idx]));
                }
            }
        } else {
            const int kind = WfcWeaponIconKind(w.item[i], w.label[i]);
            const float radBox = 44.0f * sc;
            int x0 = std::max(0, (int)floorf(icx - radBox)), x1 = std::min(W - 1, (int)ceilf(icx + radBox));
            int y0 = std::max(0, (int)floorf(icy - radBox)), y1 = std::min(H - 1, (int)ceilf(icy + radBox));
            for (int y = y0; y <= y1; y++) {
                for (int x = x0; x <= x1; x++) {
                    float lx = (x + 0.5f) - icx, ly = (y + 0.5f) - icy;
                    float rx = (lx * ct + ly * st) / sc;
                    float ry = (-lx * st + ly * ct) / sc;
                    float d = WfcWeaponIconSdf(kind, rx, ry);
                    float a = clamp01(1.35f - d * 0.72f);
                    if (a < 0.03f) continue;
                    float cr = act ? 1.0f : 0.90f, cg = act ? 0.97f : 0.99f, cb = act ? 0.88f : 1.0f;
                    int idx = y * W + x;
                    bR[idx] = std::min(1.0f, bR[idx] * (1.0f - a) + cr * a);
                    bG[idx] = std::min(1.0f, bG[idx] * (1.0f - a) + cg * a);
                    bB[idx] = std::min(1.0f, bB[idx] * (1.0f - a) + cb * a);
                    bA[idx] = std::min(1.0f, bA[idx] + a * (1.0f - bA[idx]));
                }
            }
        }
    }

    // Center weapon label nameplate at bottom of arc using GDI ONLY when hovering a weapon sector (no "Empty hand" text)
    int showIdx = (w.hot >= 0 && w.hot < w.count) ? w.hot : -1;
    static std::vector<uint32_t> px;
    px.resize((size_t)W * H);
    const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    for (int i = 0; i < W * H; i++) {
        uint32_t R = (uint32_t)(255.0f * clamp01(bR[i]));
        uint32_t G = (uint32_t)(255.0f * clamp01(bG[i]));
        uint32_t B = (uint32_t)(255.0f * clamp01(bB[i]));
        uint32_t A = (uint32_t)(255.0f * clamp01(bA[i]));
        px[i] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | (A << 24);
    }

    if (showIdx >= 0) {
        BITMAPINFO bi = {};
        bi.bmiHeader = { sizeof(BITMAPINFOHEADER), W, -64, 1, 32, BI_RGB };
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (bmp) {
            HGDIOBJ ob = SelectObject(dc, bmp);
            memset(bits, 0, (size_t)W * 64 * 4);
            RECT plate = { 86, 8, W - 86, 56 };
            HBRUSH bg = CreateSolidBrush(RGB(10, 22, 32));
            HPEN pn = CreatePen(PS_SOLID, 2, RGB(255, 160, 48));
            HGDIOBJ obr = SelectObject(dc, bg), opn = SelectObject(dc, pn);
            RoundRect(dc, plate.left, plate.top, plate.right, plate.bottom, 10, 10);
            SelectObject(dc, opn); SelectObject(dc, obr); DeleteObject(bg); DeleteObject(pn);
            HFONT f = CreateFontW(-28, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
            HGDIOBJ of = SelectObject(dc, f);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255, 196, 110));
            wchar_t up[48]; wcsncpy_s(up, w.label[showIdx], _TRUNCATE); CharUpperW(up);
            DrawTextW(dc, up, -1, &plate, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            GdiFlush();
            const uint32_t* s = (const uint32_t*)bits;
            const int yOff = H - 64;
            for (int y = 0; y < 64; y++) {
                for (int x = 86; x < W - 86; x++) {
                    uint32_t v = s[y * W + x] & 0xFFFFFF;
                    if (!v) continue;
                    float a = 0.90f;
                    uint32_t r = (uint32_t)(((v >> 16) & 255) * a);
                    uint32_t g = (uint32_t)(((v >> 8) & 255) * a);
                    uint32_t b = (uint32_t)((v & 255) * a);
                    px[(size_t)(yOff + y) * W + x] = (rgba ? (r | (g << 8) | (b << 16)) : (b | (g << 8) | (r << 16))) | ((uint32_t)(255 * a) << 24);
                }
            }
            SelectObject(dc, of); DeleteObject(f);
            SelectObject(dc, ob); DeleteObject(bmp);
        }
        DeleteDC(dc);
    }

    if (!g_weapArcChain.sc && !CreateChain(g_weapArcChain, kArcW, kArcH)) return false;
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrAcquireSwapchainImage(g_weapArcChain.sc, &ai, &idx))) return false;
    xrWaitSwapchainImage(g_weapArcChain.sc, &wi);
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    imm->UpdateSubresource(g_weapArcChain.images[idx].texture, 0, nullptr, px.data(), kArcW * 4, 0);
    imm->Release();
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(g_weapArcChain.sc, &ri);
    w.dirty = false;
    return true;
}

static bool BuildWheel(XrCompositionLayerQuad& q)
{
    if (!g_wheel.open) return false;
    if (g_cfg.holoWeaponSelect) {
        if (!DrawHoloArcWheel()) return false;
        q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        q.space = xr.localSpace;
        q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        q.subImage.swapchain = g_weapArcChain.sc;
        q.subImage.imageRect = { { 0, 0 }, { (int32_t)kArcW, (int32_t)kArcH } };
        q.pose.orientation = g_wheel.orient;
        q.pose.position = {
            g_wheel.center.x + g_wheel.up.x * 0.055f,
            g_wheel.center.y + g_wheel.up.y * 0.055f,
            g_wheel.center.z + g_wheel.up.z * 0.055f
        };
        float arcW = g_cfg.wheelSize * 1.32f;
        q.size = { arcW, arcW * ((float)kArcH / (float)kArcW) };
        return true;
    }
    if (!DrawWheel()) return false;
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_wheelChain.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)kWheelPx, (int32_t)kWheelPx } };
    q.pose.orientation = g_wheel.orient;
    q.pose.position = g_wheel.center;
    q.size = { g_cfg.wheelSize, g_cfg.wheelSize };
    return true;
}

// ---- Setup mode (see g_setup) ---------------------------------------------------------------------------------
static std::wstring IniPath() { return ModDir() + L"twfcvr.ini"; }

static int IniFloats(const wchar_t* sec, const wchar_t* key, float* out, int n)
{
    wchar_t b[256];
    GetPrivateProfileStringW(sec, key, L"", b, 256, IniPath().c_str());
    int k = 0;
    for (wchar_t *s = b, *end; k < n && *s; s = *end ? end + 1 : end, k++) {
        out[k] = wcstof(s, &end);
        if (end == s) break;
    }
    return k;
}

static void IniWriteFloats(const wchar_t* sec, const wchar_t* key, const float* v, int n)
{
    std::wstring s;
    wchar_t b[32];
    for (int i = 0; i < n; i++) { swprintf_s(b, i ? L",%.4f" : L"%.4f", v[i]); s += b; }
    WritePrivateProfileStringW(sec, key, s.c_str(), IniPath().c_str());
    ConfigFlushIni();
}

// The weapon in hand or the character changed: its own settings (or none: the global ones). They stay in g_ws only -
// g_cfg keeps the global ones (an ini write reloads g_cfg; before, the weapon's values were copied into it, every
// reload put the global ones back for a frame, and a weapon change put back ones captured at the first change).
static void TrackWeaponSetup()
{
    // the gun in hand, whether the wheel lists it or not (before: the listed one only - a gun the wheel left out kept
    // the last gun's grip, and a setup saved then went to that one)
    WeaponList wl;
    WeaponsGetList(wl);
    std::wstring who = IKCharacter();
    if (!wl.held[0] || (g_ws.name == wl.held && g_ws.character == who)) return;
    g_ws = WeaponSetup();
    g_ws.name = wl.held;
    g_ws.character = who;
    std::wstring path = IniPath(), shared = L"Weapon." + g_ws.name, own = shared + L"@" + who;
    g_ws.own = !who.empty() && GetPrivateProfileIntW(own.c_str(), L"Own", 0, path.c_str()) == 1;
    const wchar_t* sec = g_ws.own ? own.c_str() : shared.c_str();
    g_ws.grip = IniFloats(sec, L"GunGrip", g_ws.gunGrip, 7) == 7;
    g_ws.fore = IniFloats(sec, L"Foregrip", g_ws.foregrip, 3) == 3;
    g_ws.scopeSet = IniFloats(sec, L"Scope", g_ws.scope, 4) == 4;
    g_ws.gripL = IniFloats(sec, L"GunGripL", g_ws.gunGripL, 7) == 7;
    float stock;
    if (IniFloats(sec, L"Stock", &stock, 1) == 1 || IniFloats(shared.c_str(), L"Stock", &stock, 1) == 1) g_ws.stock = stock > 0.5f;
    else g_ws.stock = g_ws.name.find(L"Pistol") == std::wstring::npos;
    g_setup.dirty = true;
    Log("vr: weapon setup for %ls (%ls, %ls): grip %d, front %d, lens %d, left grip %d", g_ws.name.c_str(),
        who.empty() ? L"character unknown" : who.c_str(), g_ws.own ? L"its own" : L"shared", g_ws.grip, g_ws.fore,
        g_ws.scopeSet, g_ws.gripL);
}

// The aiming lens: right, up, forward (metres from the aim ray's origin) and size - this weapon's or the global ones.
static void ScopePlace(float s[4])
{
    if (g_ws.scopeSet) { memcpy(s, g_ws.scope, 4 * sizeof(float)); return; }
    s[0] = 0; s[1] = g_cfg.scopeUp; s[2] = g_cfg.scopeForward; s[3] = g_cfg.scopeSize;
}

static void WriteWeaponSection(const std::wstring& sec)
{
    if (g_ws.grip) IniWriteFloats(sec.c_str(), L"GunGrip", g_ws.gunGrip, 7);
    if (g_ws.fore) IniWriteFloats(sec.c_str(), L"Foregrip", g_ws.foregrip, 3);
    if (g_ws.scopeSet) IniWriteFloats(sec.c_str(), L"Scope", g_ws.scope, 4);
    if (g_ws.gripL) IniWriteFloats(sec.c_str(), L"GunGripL", g_ws.gunGripL, 7);
    WritePrivateProfileStringW(sec.c_str(), L"Reticle", nullptr, IniPath().c_str());   // (the old reticle offset)
}

// Written at once after every change (before: only on leaving the setup - a weapon change meanwhile, a crash or
// quitting lost it): to the character's own section and to the shared one (a character not set yet starts from it).
static void SaveSetup()
{
    if (!g_ws.name.empty()) {
        std::wstring shared = L"Weapon." + g_ws.name;
        if (!g_ws.character.empty()) {
            std::wstring own = shared + L"@" + g_ws.character;
            WritePrivateProfileStringW(own.c_str(), L"Own", L"1", IniPath().c_str());
            WriteWeaponSection(own);
            g_ws.own = true;
        }
        WriteWeaponSection(shared);
    }
    IniWriteFloats(L"Input", L"BeltOffset", g_cfg.beltOffset, 3);
    Log("vr: setup saved (%ls, %ls)", g_ws.name.c_str(), g_ws.character.c_str());
}

static void SetupToggle()
{
    if (g_setup.active) {
        g_setup.active = false;
        g_page = 1;   // (opens on the menu next time)
        g_calib.active = false;
        g_setup.grab = -1;
        g_setup.waitRelease = false;
        if (g_setup.weaponDirty) {
            SaveSetup();
            g_setup.weaponDirty = false;
        }
        VRHaptic(0, 0.6f, 0.12f);
        VRHaptic(1, 0.6f, 0.12f);
        VRSound(kSndBack);
        return;
    }
    XrTime t = g_lastDisplayTime.load();
    XrPosef head;
    if (!t || !xr.viewSpace || !LocateHand(xr.viewSpace, t, head)) return;
    // the panel: in front, a little low, facing the head
    XrVector3f f = Rotate(head.orientation, { 0, 0, -1 });
    float l = sqrtf(f.x * f.x + f.z * f.z);
    f = l > 1e-3f ? XrVector3f{ f.x / l, 0, f.z / l } : XrVector3f{ 0, 0, -1 };
    g_setup.panel.position = { head.position.x + f.x * 0.9f, head.position.y - 0.12f, head.position.z + f.z * 0.9f };
    XrVector3f back = { -f.x, 0, -f.z }, right = { back.z, 0, -back.x }, up = { 0, 1, 0 };   // (right = up x back)
    g_setup.panel.orientation = BasisToQuat(right, up, back);
    g_setup.active = true;
    g_setupEnteredAt = GetTickCount();
    g_setup.rotate = false;
    g_setup.grab = -1;
    g_setup.rightWas = g_setup.leftWas = g_setup.aWas = g_setup.bWas = true;   // (held buttons do nothing yet)
    g_setup.waitRelease = true;                                                // prevent same-frame phantom click on open!
    g_setup.weaponDirty = false;
    g_setup.openGuardUntil = g_setupEnteredAt + 260;
    g_settingsLoaded = false;                                                  // always re-read live INI values on open
    if (g_settingTab != kVRMenuNetTab) MenuSelectTab(g_settingTab, false);
    g_setup.at = g_setupEnteredAt;
    g_setup.dirty = true;
    VRHaptic(0, 0.5f, 0.1f);
    VRHaptic(1, 0.5f, 0.1f);
    VRSound(kSndReveal);
    Log("vr: setup mode (%ls)", g_ws.name.c_str());
}

static void UpdateSetup(XINPUT_GAMEPAD& p, const float grip[2], DWORD now)
{
    Setup& s = g_setup;
    if (now - g_setupEnteredAt > 180000) { SetupToggle(); return; }   // (left on: back to the game after 3 min)
    XrTime t = g_lastDisplayTime.load();
    float dt = std::min((now - s.at) / 1000.0f, 0.1f);
    s.at = now;
    XrPosef head;
    if (t && xr.viewSpace && LocateHand(xr.viewSpace, t, head)) s.cube[1] = { head.position.x, head.position.y - 0.55f, head.position.z };
    else return;

    // the menu (page 1), VR controls guide (page 2), and weapon page (0, gameplay only): Y switches back to menu
    static bool yWas = true;
    bool y = GetBool(xr.btn[kY]);
    if (y && !yWas) {
        if (g_page == 2) { g_page = 1; s.dirty = true; VRHaptic(0, 0.3f, 0.03f); }
        else if (CameraInGameplay()) { g_page ^= 1; s.dirty = true; g_calib.active = false; s.grab = -1; VRHaptic(0, 0.3f, 0.03f); }
    }
    yWas = y;
    if (g_page == 1 || g_page == 2 || !CameraInGameplay()) {
        if (g_page == 0) g_page = 1;
        UpdateSettingsPage(t, head, now);
        s.rightWas = s.leftWas = s.aWas = s.bWas = true;   // (held into the weapon page: nothing happens yet)
        p = {};
        return;
    }
    if (s.grab != 0) s.cube[0] = { g_forePos.x, g_forePos.y, g_forePos.z };
    // the gun's hand (G: the right one, or the left when the gun is there) sets the grip, the other (S) moves the zones
    const int G = GunIdx(), S = G ^ 1;
    XrPosef rawAim, rawGrip, lp;
    bool haveRight = LocateHand(xr.aimSpace[G], t, rawAim) && LocateHand(xr.gripSpace[G], t, rawGrip);
    bool haveLeft = LocateHand(xr.gripSpace[S], t, lp);

    // the gun hand's grip held: the gun stays where it is, the hand moves to where it should hold it
    bool rg = grip[G] > (s.rightWas ? 0.35f : 0.6f);
    if (rg && !s.rightWas) {
        XrPosef aim;
        XrVector3f gp;
        if (LocateRightAim(t, aim, &gp)) { g_calib.aim = aim; g_calib.grip = gp; g_calib.active = true; VRHaptic(G, 0.4f, 0.05f); }
    } else if (!rg && s.rightWas && g_calib.active && haveRight) {
        XrQuaternionf inv = QuatConj(rawAim.orientation);
        XrVector3f d = Rotate(inv, { g_calib.grip.x - rawGrip.position.x, g_calib.grip.y - rawGrip.position.y, g_calib.grip.z - rawGrip.position.z });
        // the left hand keeps a placement of its own per weapon (GunGripL), not the right one mirrored
        float cur[7];
        GunGripFor(G, cur);
        XrQuaternionf r = s.rotate ? QuatMul(inv, g_calib.aim.orientation) : XrQuaternionf{ cur[0], cur[1], cur[2], cur[3] };
        float g[7] = { r.x, r.y, r.z, r.w, d.x, d.y, d.z };
        if (G == 1 && VRGunHand() < 0) {   // the empty right hand: a placement of its own (not a weapon's)
            memcpy(g_cfg.emptyGripR, g, sizeof(g));
            IniWriteFloats(L"VR", L"EmptyGripR", g, 7);
        } else if (G == 1) {
            memcpy(g_ws.gunGrip, g, sizeof(g));
            g_ws.grip = true;
            g_setup.weaponDirty = true;
            SaveSetup();
        } else {
            memcpy(g_ws.gunGripL, g, sizeof(g));
            g_ws.gripL = true;
            g_setup.weaponDirty = true;
            SaveSetup();
        }
        g_calib.active = false;
        s.dirty = true;
        VRHaptic(G, 0.8f, 0.1f);
    }
    s.rightWas = rg;

    // the other hand's grip at a green cube: carry it
    bool lg = grip[S] > (s.leftWas ? 0.35f : 0.6f);
    XrVector3f hand = haveLeft ? lp.position : XrVector3f{};
    if (lg && !s.leftWas && haveLeft) {
        float best = 0.14f;
        for (int i = 0; i < 2; i++) {
            float dx = s.cube[i].x - hand.x, dy = s.cube[i].y - hand.y, dz = s.cube[i].z - hand.z, d = sqrtf(dx * dx + dy * dy + dz * dz);
            if (d < best) { best = d; s.grab = i; s.grabOffset = { dx, dy, dz }; }
        }
        if (s.grab >= 0) VRHaptic(S, 0.4f, 0.05f);
    }
    if (s.grab >= 0 && haveLeft) s.cube[s.grab] = { hand.x + s.grabOffset.x, hand.y + s.grabOffset.y, hand.z + s.grabOffset.z };
    if (!lg && s.leftWas && s.grab >= 0) {
        const XrVector3f& c = s.cube[s.grab];
        if (s.grab == 0) {
            XrPosef aim;
            XrVector3f gp;
            if (LocateRightAim(t, aim, &gp)) {   // relative to the gun hand's grip, in the gun's aim axes
                XrVector3f f = Rotate(QuatConj(aim.orientation), { c.x - gp.x, c.y - gp.y, c.z - gp.z });
                if (G == 0) f.x = -f.x;   // (kept as for the right hand: the left one mirrors it)
                g_ws.foregrip[0] = f.x; g_ws.foregrip[1] = f.y; g_ws.foregrip[2] = f.z;
                g_ws.fore = true;
            }
        } else {   // the pouch, from the eyes: right, up, forward
            XrVector3f fw = Rotate(head.orientation, { 0, 0, -1 });
            float l = sqrtf(fw.x * fw.x + fw.z * fw.z);
            fw = l > 1e-3f ? XrVector3f{ fw.x / l, 0, fw.z / l } : XrVector3f{ 0, 0, -1 };
            XrVector3f d = { c.x - head.position.x, c.y - head.position.y, c.z - head.position.z };
            g_cfg.beltOffset[0] = d.x * -fw.z + d.z * fw.x;
            g_cfg.beltOffset[1] = d.y;
            g_cfg.beltOffset[2] = d.x * fw.x + d.z * fw.z;
        }
        g_setup.weaponDirty = true;
        SaveSetup();
        s.grab = -1;
        s.dirty = true;
        VRHaptic(0, 0.8f, 0.1f);
    }
    s.leftWas = lg;

    // B: the rotation is set too; A: this weapon back to the defaults
    bool b = GetBool(xr.btn[kB]), a = GetBool(xr.btn[kA]);
    if (b && !s.bWas) { s.rotate = !s.rotate; s.dirty = true; VRHaptic(1, 0.3f, 0.03f); }
    if (a && !s.aWas && !g_ws.name.empty()) {
        // this character's: its own section emptied, Own=1 kept (the defaults, not the shared ones); no character
        // known - the shared section
        std::wstring sec = L"Weapon." + g_ws.name;
        if (!g_ws.character.empty()) sec += L"@" + g_ws.character;
        WritePrivateProfileStringW(sec.c_str(), nullptr, nullptr, IniPath().c_str());   // (the whole section)
        if (!g_ws.character.empty()) WritePrivateProfileStringW(sec.c_str(), L"Own", L"1", IniPath().c_str());
        g_ws.name.clear();   // reload
        TrackWeaponSetup();
        Log("vr: setup of %ls reset", sec.c_str());
        VRHaptic(1, 0.8f, 0.2f);
    }
    s.aWas = a; s.bWas = b;

    (void)dt;
    p = {};   // the game gets nothing meanwhile (no shots, no steps)
}

// The VR menu's footer for the RenderScale row: the size the game renders now, what the selected scale gives from the
// next start, and the limit (the Steam exe's 2 GB address space caps it at 1600, so most scales give the same size).
static void RenderSizeHint(float scale, wchar_t* out, size_t cap)
{
    const int lim = MaxRenderSide();
    wchar_t limTxt[96];
    if (IsLowVirtualMemory())
        swprintf_s(limTxt, Tr(L"\x043F\x0440\x0435\x0434\x0435\x043B Steam %d (2 \x0413\x0411 \x043F\x0430\x043C\x044F\x0442\x0438)",
                              L"Steam limit %d (2 GB memory)"), lim);
    else
        swprintf_s(limTxt, Tr(L"\x043F\x0440\x0435\x0434\x0435\x043B %d (MaxRenderSize)", L"limit %d (MaxRenderSize)"), lim);
    wchar_t mid[128];
    if (scale <= 0.0f) {
        swprintf_s(mid, L"%ls", Tr(L"0 \x2192 \x0440\x0430\x0437\x043C\x0435\x0440 \x0438\x0437 ini (RenderWidth/Height)",
                                   L"0 \x2192 size from the ini (RenderWidth/Height)"));
    } else if (!g_rsHaveHeadset) {
        swprintf_s(mid, L"%ls", Tr(L"\x0440\x0430\x0437\x043C\x0435\x0440 \x0448\x043B\x0435\x043C\x0430 \x2014 \x0441\x043E \x0441\x043B\x0435\x0434\x0443\x044E\x0449\x0435\x0433\x043E \x0437\x0430\x043F\x0443\x0441\x043A\x0430",
                                   L"headset size from the next start"));
    } else {
        const int raw = RenderSideRaw(g_rsHeadset.rec, g_rsHeadset.tan, scale), got = std::min(raw, lim);
        if (raw > got)
            swprintf_s(mid, Tr(L"%.2f \x2192 %dx%d (\x043D\x0443\x0436\x043D\x043E %d)", L"%.2f \x2192 %dx%d (wants %d)"), scale, got, got, raw);
        else
            swprintf_s(mid, L"%.2f \x2192 %dx%d", scale, got, got);
    }
    swprintf_s(out, cap, Tr(L"\x0421\x0435\x0439\x0447\x0430\x0441 %dx%d  \x00B7  %ls  \x00B7  %ls", L"Now %dx%d  \x00B7  %ls  \x00B7  %ls"),
               g_cfg.renderWidth, g_cfg.renderHeight, mid, limTxt);
}

// The Cybertronian tabbed VR settings menu (page 1, shown first): 5 category tabs (incl. ONLINE server browser),
// comfort presets (@preset), laser from either hand + sticks + A/B, every change written to twfcvr.ini and reloaded live.

struct SettingItem { int tab; const wchar_t* sec; const wchar_t* key; const wchar_t* label; const wchar_t* en; float def, step, lo, hi; };   // sec null: an action or '#' header
static const int kMenuTabCount = 6;
static const wchar_t* const kMenuTabRu[kMenuTabCount] = {
    L"\x041E\x0421\x041D\x041E\x0412\x041D\x041E\x0415",   // ОСНОВНОЕ
    L"\x0422\x0415\x041B\x041E",                           // ТЕЛО
    L"\x0414\x0412\x0418\x0416\x0415\x041D\x0418\x0415",   // ДВИЖЕНИЕ
    L"\x041E\x0420\x0423\x0416\x0418\x0415",               // ОРУЖИЕ
    L"\x0414\x0415\x0419\x0421\x0422\x0412\x0418\x042F",   // ДЕЙСТВИЯ
    L"\x042D\x041A\x0420\x0410\x041D"                      // ЭКРАН
};
static const wchar_t* const kMenuTabEn[kMenuTabCount] = { L"MAIN", L"BODY", L"MOVEMENT", L"WEAPONS", L"ACTIONS", L"DISPLAY" };

static const SettingItem kSettings[] = {
    // Tab 0: MAIN (quick setup)
    { 0, nullptr, L"#", L"\x0411\x044B\x0441\x0442\x0440\x0430\x044F \x043D\x0430\x0441\x0442\x0440\x043E\x0439\x043A\x0430", L"Quick setup", 0, 0, 0, 0 },
    { 0, nullptr, L"@preset", L"\x041F\x0440\x0435\x0441\x0435\x0442 \x043A\x043E\x043C\x0444\x043E\x0440\x0442\x0430 VR", L"VR comfort preset", 0, 0, 0, 0 },
    { 0, nullptr, L"@lang", L"Language / \x042F\x0437\x044B\x043A", L"Language / \x042F\x0437\x044B\x043A", 0, 0, 0, 0 },
    { 0, nullptr, L"@controls", L"\x0421\x0445\x0435\x043C\x0430 \x0443\x043F\x0440\x0430\x0432\x043B\x0435\x043D\x0438\x044F VR", L"VR controls guide", 0, 0, 0, 0 },
    { 0, nullptr, L"@tpose", L"\x0410\x0432\x0442\x043E-\x043A\x0430\x043B\x0438\x0431\x0440\x043E\x0432\x043A\x0430 \x0440\x043E\x0441\x0442\x0430 (T-\x043F\x043E\x0437\x0430)", L"Auto-calibrate body (T-Pose)", 0, 0, 0, 0 },
    { 0, nullptr, L"@camera", L"\x041F\x043E\x043B\x043E\x0436\x0435\x043D\x0438\x0435 \x043A\x0430\x043C\x0435\x0440\x044B \x043C\x0430\x0448\x0438\x043D\x044B (\x0442\x044F\x043D\x0443\x0442\x044C \x0433\x0440\x0438\x043F\x043E\x043C)", L"Vehicle camera position (drag with grip)", 0, 0, 0, 0 },
    { 0, L"VR", L"FloorMatchScale", L"\x041F\x043E\x043B \x043A \x043F\x043E\x043B\x0443 (\x0432\x044B\x043A\x043B = \x0441\x0438\x0434\x044F)", L"Match floor (off = seated)", 1, 1, 0, 1 },

    // Tab 1: BODY (visibility, collisions, proportions)
    { 1, nullptr, L"#", L"\x0412\x0438\x0434\x0438\x043C\x043E\x0441\x0442\x044C \x0442\x0435\x043B\x0430", L"Body visibility", 0, 0, 0, 0 },
    { 1, L"VR", L"ShowBody", L"\x0422\x0435\x043B\x043E: 0 \x0440\x0443\x043A\x0438, 1+\x043D\x043E\x0433\x0438, 2 \x0432\x0441\x0451", L"Body: 0 arms, 1+legs, 2 all", 1, 1, 0, 2 },
    { 1, L"VR", L"CrouchLegs", L"\x041F\x043E\x043B\x043D\x044B\x0439 VRIK \x043D\x043E\x0433 \x0438 \x0441\x043F\x0438\x043D\x044B", L"Full VRIK legs & spine", 1, 1, 0, 1 },
    { 1, L"VR", L"FingerPoses", L"\x041F\x0430\x043B\x044C\x0446\x044B \x043F\x043E \x043A\x043E\x043D\x0442\x0440\x043E\x043B\x043B\x0435\x0440\x0443", L"Fingers follow controller", 1, 1, 0, 1 },
    { 1, nullptr, L"#", L"\x0421\x0442\x043E\x043B\x043A\x043D\x043E\x0432\x0435\x043D\x0438\x044F", L"Collisions", 0, 0, 0, 0 },
    { 1, L"VR", L"HandCollision", L"\x041A\x043E\x043B\x043B\x0438\x0437\x0438\x044F \x0440\x0443\x043A \x0441\x043E \x0441\x0442\x0435\x043D\x0430\x043C\x0438", L"Physical hand wall collision", 1, 1, 0, 1 },
    { 1, L"VR", L"PhysPushback", L"\x041E\x0442\x0442\x0430\x043B\x043A\x0438\x0432\x0430\x043D\x0438\x0435 \x0442\x0435\x043B\x0430 \x0440\x0443\x043A\x0430\x043C\x0438 \x043E\x0442 \x0441\x0442\x0435\x043D", L"Wall pushback from bare hands", 1, 1, 0, 1 },
    { 1, L"VR", L"TightWallApproach", L"\x0423\x0437\x043A\x0438\x0439 \x0445\x0438\x0442\x0431\x043E\x043A\x0441 \x0443 \x0441\x0442\x0435\x043D \x0438 \x043F\x0440\x0438\x0441\x0435\x0434", L"Narrow wall hitbox & crouch capsule", 1, 1, 0, 1 },
    { 1, nullptr, L"#", L"\x0420\x0430\x0437\x043C\x0435\x0440\x044B", L"Size", 0, 0, 0, 0 },
    { 1, L"VR", L"HandScale", L"\x0420\x0430\x0437\x043C\x0435\x0440 \x043A\x0438\x0441\x0442\x0435\x0439", L"Hand size", 0.65f, 0.05f, 0.2f, 1.5f },
    { 1, L"VR", L"ArmSize", L"\x0420\x0430\x0437\x043C\x0435\x0440 \x0440\x0443\x043A", L"Arm size", 0.65f, 0.05f, 0.3f, 1.2f },
    { 1, L"VR", L"ArmLength", L"\x0414\x043B\x0438\x043D\x0430 \x0440\x0443\x043A", L"Arm length", 1.00f, 0.05f, 0.50f, 1.50f },

    // Tab 2: MOVEMENT (walking & turning, physical locomotion, transformation, vehicle)
    { 2, nullptr, L"#", L"\x0425\x043E\x0434\x044C\x0431\x0430 \x0438 \x043F\x043E\x0432\x043E\x0440\x043E\x0442", L"Walking & turning", 0, 0, 0, 0 },
    { 2, L"Input", L"MoveByHead", L"\x041A\x0443\x0440\x0441 \x0445\x043E\x0434\x044C\x0431\x044B: 0 \x043F\x0440\x0430\x0432., 1 \x0432\x0437\x0433\x043B\x044F\x0434, 2 \x043B\x0435\x0432.", L"Walk dir: 0 right, 1 head, 2 left", 1, 1, 0, 2 },
    { 2, L"Input", L"SmoothTurnSpeed", L"\x0421\x043A\x043E\x0440\x043E\x0441\x0442\x044C \x043F\x043E\x0432\x043E\x0440\x043E\x0442\x0430", L"Turn speed", 225, 15, 30, 360 },
    { 2, L"Input", L"SnapTurnDegrees", L"\x041F\x043E\x0432\x043E\x0440\x043E\x0442 \x0440\x044B\x0432\x043A\x043E\x043C (0 = \x043F\x043B\x0430\x0432\x043D\x043E)", L"Snap turn (0 = smooth)", 0, 15, 0, 90 },
    { 2, L"VR", L"StickCrouch", L"\x041F\x0440\x0438\x0441\x0435\x0434 \x043F\x0440\x0430\x0432\x044B\x043C \x0441\x0442\x0438\x043A\x043E\x043C (\x0432\x0432\x0435\x0440\x0445/\x0432\x043D\x0438\x0437)", L"Right-stick crouch (up/down)", 1, 1, 0, 1 },
    { 2, nullptr, L"#", L"\x0424\x0438\x0437\x0438\x043A\x0430 \x0434\x0432\x0438\x0436\x0435\x043D\x0438\x044F", L"Locomotion physics", 0, 0, 0, 0 },
    { 2, L"VR", L"PhysLocomotion", L"\x0424\x0438\x0437\x0438\x0447\x0435\x0441\x043A\x043E\x0435 \x0434\x0432\x0438\x0436\x0435\x043D\x0438\x0435", L"Physical locomotion", 1, 1, 0, 1 },
    { 2, L"VR", L"BonelabSprint", L"\x0411\x0435\x0433 \x0441\x0442\x0438\x043A\x043E\x043C / \x0432\x0437\x043C\x0430\x0445\x0430\x043C\x0438 \x0440\x0443\x043A", L"Sprint (stick / arm-swing)", 1, 1, 0, 1 },
    { 2, L"VR", L"PhysClimb", L"\x041B\x0430\x0437\x0430\x043D\x0438\x0435 \x0440\x0443\x043A\x0430\x043C\x0438 \x043F\x043E \x0443\x0441\x0442\x0443\x043F\x0430\x043C", L"Hand climbing & mantling", 1, 1, 0, 1 },
    { 2, nullptr, L"#", L"\x0422\x0440\x0430\x043D\x0441\x0444\x043E\x0440\x043C\x0430\x0446\x0438\x044F", L"Transformation", 0, 0, 0, 0 },
    { 2, L"Input", L"TransformGesture", L"\x0416\x0435\x0441\x0442 \x0442\x0440\x0430\x043D\x0441\x0444\x043E\x0440\x043C\x0430\x0446\x0438\x0438 (\x0440\x0443\x043A\x0438 \x0432 \x0441\x0442\x043E\x0440\x043E\x043D\x044B)", L"Transform gesture (spread grips)", 1, 1, 0, 1 },
    { 2, L"VR", L"TransformMode", L"\x0422\x0440\x0430\x043D\x0441\x0444\x043E\x0440\x043C\x0430\x0446\x0438\x044F: 0 \x0432\x044B\x043A\x043B, 1 1-\x0435 \x043B., 2 \x043E\x0440\x0431\x0438\x0442\x0430", L"Transformation: 0 off, 1 1P, 2 orbit", 2, 1, 0, 2 },
    { 2, nullptr, L"#", L"\x0422\x0440\x0430\x043D\x0441\x043F\x043E\x0440\x0442", L"Vehicle", 0, 0, 0, 0 },
    { 2, L"VR", L"VehicleCamera", L"\x041C\x0430\x0448\x0438\x043D\x0430: \x0432\x0438\x0434 \x043E\x0442 3-\x0433\x043E \x043B\x0438\x0446\x0430 (\x0441\x0437\x0430\x0434\x0438)", L"Vehicle: third-person view (behind)", 1, 1, 0, 1 },
    { 2, L"VR", L"VehicleLeftSteer", L"\x0422\x0440\x0430\x043D\x0441\x043F\x043E\x0440\x0442: \x043A\x0443\x0440\x0441 \x043B\x0435\x0432\x043E\x0439 \x043F\x0440\x0438 \x0443\x0441\x043A\x043E\x0440\x0435\x043D\x0438\x0438", L"Vehicles: left-hand steer on boost", 1, 1, 0, 1 },
    { 2, L"VR", L"JetCameraLock", L"\x0421\x0430\x043C\x043E\x043B\x0451\x0442: \x0437\x0430\x0446\x0435\x043F \x043A\x0430\x043C\x0435\x0440\x044B \x0437\x0430 \x043A\x0443\x0440\x0441\x043E\x043C", L"Jet: camera heading lock", 0, 1, 0, 1 },
    { 2, L"VR", L"VehicleHeadAim", L"\x0422\x0430\x043D\x043A\x0438: \x043F\x0440\x0438\x0446\x0435\x043B \x0432\x0437\x0433\x043B\x044F\x0434\x043E\x043C", L"Tanks: aim with your gaze", 0, 1, 0, 1 },

    // Tab 3: WEAPONS (grip, shooting, weapon select, haptics)
    { 3, nullptr, L"#", L"\x0425\x0432\x0430\x0442", L"Grip", 0, 0, 0, 0 },
    { 3, nullptr, L"@weapon", L"\x041D\x0430\x0441\x0442\x0440\x043E\x0439\x043A\x0430 \x043E\x0440\x0443\x0436\x0438\x044F: \x0445\x0432\x0430\x0442, \x0446\x0435\x0432\x044C\x0451, \x043F\x043E\x0434\x0441\x0443\x043C\x043E\x043A", L"Weapon setup: grip, foregrip, pouch", 0, 0, 0, 0 },
    { 3, L"Input", L"TwoHanded", L"\x0414\x0432\x0443\x0440\x0443\x0447\x043D\x044B\x0439 \x0445\x0432\x0430\x0442", L"Two-handed grip", 1, 1, 0, 1 },
    { 3, L"Input", L"Gunstock", L"\x041F\x0440\x0438\x043A\x043B\x0430\x0434: 0 \x043D\x0435\x0442, 1 \x043F\x043B\x0435\x0447\x043E, 2 \x0446\x0435\x0432\x044C\x0451", L"Virtual stock: 0 off, 1 shoulder, 2 front", 2, 1, 0, 2 },
    { 3, L"VR", L"WeaponScale", L"\x0420\x0430\x0437\x043C\x0435\x0440 \x043E\x0440\x0443\x0436\x0438\x044F", L"Weapon size", 0.65f, 0.05f, 0.2f, 1.5f },
    { 3, nullptr, L"#", L"\x0421\x0442\x0440\x0435\x043B\x044C\x0431\x0430 \x0438 \x0432\x044B\x0431\x043E\x0440", L"Shooting & select", 0, 0, 0, 0 },
    { 3, L"Input", L"RecoilScale", L"\x0424\x0438\x0437\x0438\x0447\x0435\x0441\x043A\x0430\x044F \x043E\x0442\x0434\x0430\x0447\x0430 (VR)", L"Physical weapon recoil (VR)", 1.0f, 0.25f, 0.0f, 2.0f },
    { 3, L"VR", L"Reticle", L"\x041A\x043E\x043B\x044C\x0446\x043E \x043F\x0440\x0438\x0446\x0435\x043B\x0430", L"Aim ring", 1, 1, 0, 1 },
    { 3, L"Input", L"HoloWeaponSelect", L"\x0413\x043E\x043B\x043E-\x0434\x0443\x0433\x0430 \x043A\x043E\x043B\x0435\x0441\x0430 \x043E\x0440\x0443\x0436\x0438\x044F", L"Holo-arc weapon selector", 1, 1, 0, 1 },
    { 3, nullptr, L"#", L"\x0412\x0438\x0431\x0440\x0430\x0446\x0438\x044F", L"Haptics", 0, 0, 0, 0 },
    { 3, L"Input", L"WeaponHaptics", L"\x041E\x0442\x0434\x0430\x0447\x0430 \x043E\x0440\x0443\x0436\x0438\x044F: 0 \x043D\x0435\x0442, 1 \x0440\x0443\x043A\x0430, 2 \x043E\x0431\x0435", L"Weapon recoil: 0 off, 1 gun, 2 both", 1, 1, 0, 2 },
    { 3, L"Input", L"WeaponHapticsStrength", L"\x0421\x0438\x043B\x0430 \x043E\x0442\x0434\x0430\x0447\x0438 \x043E\x0440\x0443\x0436\x0438\x044F", L"Weapon recoil strength", 1.0f, 0.1f, 0, 1 },
    { 3, L"Input", L"HitHaptics", L"\x0412\x0438\x0431\x0440\x043E\x043E\x0442\x043A\x043B\x0438\x043A \x043F\x043E\x043F\x0430\x0434\x0430\x043D\x0438\x044F", L"Enemy hit feedback", 1, 1, 0, 1 },
    { 3, L"Input", L"GameRumble", L"\x0412\x0438\x0431\x0440\x0430\x0446\x0438\x044F \x0438\x0433\x0440\x044B (\x0432\x0437\x0440\x044B\x0432\x044B, \x0443\x0434\x0430\x0440\x044B)", L"Game rumble (explosions, hits)", 1, 1, 0, 1 },

    // Tab 4: ACTIONS (grab & throw, grenades & wrist)
    { 4, nullptr, L"#", L"\x0417\x0430\x0445\x0432\x0430\x0442 \x0438 \x0431\x0440\x043E\x0441\x043A\x0438", L"Grab & throw", 0, 0, 0, 0 },
    { 4, L"Input", L"GripUse", L"\x0413\x0440\x0438\x043F = \x0434\x0435\x0439\x0441\x0442\x0432\x0438\x0435 (\x0432\x0437\x044F\x0442\x044C, \x0440\x044B\x0447\x0430\x0433, \x0441\x0435\x0441\x0442\x044C)", L"Grip = use (take, lever, get in)", 1, 1, 0, 1 },
    { 4, L"Input", L"ThrowAssist", L"\x0414\x043E\x0432\x043E\x0434\x043A\x0430 \x0431\x0440\x043E\x0441\x043A\x043E\x0432 \x043A \x0446\x0435\x043B\x0438", L"Throw aim assist", 1, 1, 0, 1 },
    { 4, nullptr, L"#", L"\x0413\x0440\x0430\x043D\x0430\x0442\x044B \x0438 \x0437\x0430\x043F\x044F\x0441\x0442\x044C\x0435", L"Grenades & wrist", 0, 0, 0, 0 },
    { 4, L"Input", L"GrenadeGrab", L"\x0413\x0440\x0430\x043D\x0430\x0442\x044B \x0441 \x043F\x0430\x043D\x0435\x043B\x0438 \x043D\x0430 \x0440\x0443\x043A\x0435", L"Grenades from wrist dock", 1, 1, 0, 1 },
    { 4, L"HUD", L"WristMenu", L"\x041F\x0430\x043D\x0435\x043B\x044C \x043F\x0440\x0435\x0434\x043C\x0435\x0442\x043E\x0432 \x043D\x0430 \x043B\x0435\x0432\x043E\x0439 \x0440\x0443\x043A\x0435", L"Left-wrist item/grenade dock", 1, 1, 0, 1 },

    // Tab 5: DISPLAY (image, HUD, cutscenes, game menu room & screen)
    { 5, nullptr, L"#", L"\x0418\x0437\x043E\x0431\x0440\x0430\x0436\x0435\x043D\x0438\x0435", L"Image", 0, 0, 0, 0 },
    { 5, L"VR", L"RenderScale", L"\x0420\x0430\x0437\x0440\x0435\x0448\x0435\x043D\x0438\x0435 (\x043F\x043E\x0441\x043B\x0435 \x043F\x0435\x0440\x0435\x0437\x0430\x043F\x0443\x0441\x043A\x0430)", L"Resolution scale (after restart)", 1.0f, 0.05f, 0, 2 },
    { 5, L"VR", L"MotionBlur", L"\x0420\x0430\x0437\x043C\x044B\x0442\x0438\x0435 \x0432 \x0434\x0432\x0438\x0436\x0435\x043D\x0438\x0438 (MotionBlur)", L"Motion Blur (0 = crisp VR)", 0, 1, 0, 1 },
    { 5, L"VR", L"DisableDof", L"\x0423\x0431\x0440\x0430\x0442\x044C \x0431\x043B\x0438\x0436\x043D\x0435\x0435 \x0440\x0430\x0437\x043C\x044B\x0442\x0438\x0435 (DOF)", L"Disable near/cutscene DOF blur", 1, 1, 0, 1 },
    { 5, L"HUD", L"DamageVignette", L"\x0412\x0438\x043D\x044C\x0435\x0442\x043A\x0430 \x0443\x0440\x043E\x043D\x0430 \x0432 \x0433\x043B\x0430\x0437\x0430\x0445", L"Damage vignette in eyes", 1, 1, 0, 1 },
    { 5, nullptr, L"#", L"HUD \x0438 \x0441\x0443\x0431\x0442\x0438\x0442\x0440\x044B", L"HUD & subtitles", 0, 0, 0, 0 },
    { 5, L"HUD", L"Minimal", L"\x041A\x043E\x0440\x043E\x0442\x043A\x0438\x0439 HUD", L"Short HUD", 1, 1, 0, 1 },
    { 5, L"HUD", L"MarkersInEyes", L"\x041C\x0435\x0442\x043A\x0438 \x0432 \x0433\x043B\x0430\x0437\x0430", L"Markers in the 3D view", 1, 1, 0, 1 },
    { 5, L"HUD", L"ButtonHints", L"\x041F\x043E\x0434\x0441\x043A\x0430\x0437\x043A\x0438 \x043A\x043D\x043E\x043F\x043A\x0430\x043C\x0438 VR", L"VR controller button hints", 1, 1, 0, 1 },
    { 5, L"HUD", L"PromptIcons", L"\x0418\x043A\x043E\x043D\x043A\x0438 \x0436\x0435\x0441\x0442\x043E\x0432 \x043D\x0430 \x043F\x043E\x0434\x0441\x043A\x0430\x0437\x043A\x0430\x0445", L"Gesture icons on prompts", 1, 1, 0, 1 },
    { 5, L"HUD", L"ControllerIcons", L"\x0418\x043A\x043E\x043D\x043A\x0438 \x043A\x043E\x043D\x0442\x0440\x043E\x043B\x043B\x0435\x0440\x0430 (0=\x0410\x0432\x0442\x043E,1=Quest,2=Index,3=PSVR2,4=Pico,5=WMR)", L"Controller icons (0=Auto,1=Quest,2=Index,3=PSVR2,4=Pico,5=WMR)", 0, 1, 0, 5 },
    { 5, L"HUD", L"ControlHints", L"\x041F\x043E\x0434\x0441\x043A\x0430\x0437\x043A\x0438 VR-\x0443\x043F\x0440\x0430\x0432\x043B\x0435\x043D\x0438\x044F \x0432 \x0438\x0433\x0440\x0435", L"In-game VR control tips", 1, 1, 0, 1 },
    { 5, L"HUD", L"SubtitleLayer", L"\x0421\x0443\x0431\x0442\x0438\x0442\x0440\x044B \x043E\x0442\x0434\x0435\x043B\x044C\x043D\x044B\x043C \x0441\x043B\x043E\x0435\x043C", L"Subtitles separate layer", 1, 1, 0, 1 },
    { 5, L"HUD", L"SubtitleScale", L"\x041C\x0430\x0441\x0448\x0442\x0430\x0431 \x0441\x0443\x0431\x0442\x0438\x0442\x0440\x043E\x0432", L"Subtitle text scale", 1.35f, 0.1f, 0.5f, 2.5f },
    { 5, L"HUD", L"Distance", L"\x041F\x0430\x043D\x0435\x043B\x044C HUD: \x0440\x0430\x0441\x0441\x0442\x043E\x044F\x043D\x0438\x0435", L"HUD panel distance", 1.6f, 0.1f, 0.5f, 4 },
    { 5, L"Input", L"UISound", L"\x0417\x0432\x0443\x043A\x0438 VR-\x0438\x043D\x0442\x0435\x0440\x0444\x0435\x0439\x0441\x0430", L"VR UI & interaction sounds", 1, 1, 0, 1 },
    { 5, nullptr, L"#", L"\x041A\x0430\x0442\x0441\x0446\x0435\x043D\x044B \x0438 \x043C\x0435\x043D\x044E", L"Cutscenes & menu", 0, 0, 0, 0 },
    { 5, L"VR", L"Cutscenes3D", L"\x0417\x0430\x0441\x0442\x0430\x0432\x043A\x0438 \x0432 3D", L"Cutscenes in 3D", 1, 1, 0, 1 },
    { 5, L"VR", L"CutsceneExitGlide", L"\x041F\x043B\x0430\x0432\x043D\x044B\x0439 \x0432\x043B\x0451\x0442 \x0432 \x0433\x043B\x0430\x0437\x0430 \x043F\x043E\x0441\x043B\x0435 \x043A\x0430\x0442\x0441\x0446\x0435\x043D\x044B", L"Smooth cutscene exit glide", 1, 1, 0, 1 },
    { 5, L"VR", L"MenuRoomTheme", L"\x0424\x043E\x043D \x043C\x0435\x043D\x044E (0 = \x041A\x0438\x0431\x0435\x0440\x0442\x0440\x043E\x043D 360, 1 = \x043A\x0443\x043F\x043E\x043B)", L"Menu 360 room (0 = Cybertron, 1 = dome)", 0, 1, 0, 1 },
    { 5, L"VR", L"MenuCurved", L"\x0418\x0437\x043E\x0433\x043D\x0443\x0442\x044B\x0439 \x044D\x043A\x0440\x0430\x043D \x043C\x0435\x043D\x044E (16:9)", L"Curved 16:9 menu screen", 1, 1, 0, 1 },
};
static const int kSettingCount = sizeof(kSettings) / sizeof(kSettings[0]);
static const int kMenuTabY = 58, kMenuTabH = 36, kMenuTop = 108, kMenuRowH = 36, kMenuRows = 10, kMenuValueX = 525;
static const int kNetSubY = 102, kNetSubH = 34, kNetHostTop = 144, kNetHostRows = 8;
static const int kSrvHdrY = 144, kSrvHdrH = 24, kSrvTop = 172, kSrvRowH = 38, kSrvVisRows = 7;

static std::vector<NetServerEntry> FilterNetServers(const NetUiState& st)
{
    std::vector<NetServerEntry> out;
    out.reserve(st.servers.size());
    for (const auto& s : st.servers) {
        if (st.serverFilter == 1 && s.source != kSrvSteam) continue;
        if (st.serverFilter == 2 && s.source != kSrvLan) continue;
        if (st.serverFilter == 3 && s.source != kSrvSaved) continue;
        out.push_back(s);
    }
    return out;
}
static float g_settingValue[kSettingCount];
static std::wstring g_settingsWho;

static int TabItems(int tab, int outIdx[kSettingCount])
{
    int n = 0;
    for (int i = 0; i < kSettingCount; i++)
        if (kSettings[i].tab == tab) outIdx[n++] = i;
    return n;
}

static bool IsHeader(const SettingItem& it) { return !it.sec && it.key && it.key[0] == L'#'; }

static int SelSkip(const int* idxs, int n, int sel, int step)
{
    if (n <= 0) return 0;
    sel = std::min(std::max(sel, 0), n - 1);
    for (int k = 0; k < n; k++, sel = (sel + step + n) % n)
        if (!IsHeader(kSettings[idxs[sel]])) return sel;
    return 0;
}

static void SelInView(const int* idxs, int n, int visRows)
{
    int top = g_settingSel;
    if (top > 0 && top < n && IsHeader(kSettings[idxs[top - 1]])) top--;
    if (top < g_settingFirst) g_settingFirst = top;
    if (g_settingSel >= g_settingFirst + visRows) g_settingFirst = g_settingSel - visRows + 1;
}

static void MenuSelectTab(int tab, bool resetToFirst)
{
    if (tab < 0 || tab >= kMenuTabCount) return;
    g_settingTab = tab;
    int idxs[kSettingCount];
    int n = TabItems(tab, idxs);
    if (tab == kVRMenuNetTab) {
        if (resetToFirst) { g_settingSel = 0; g_settingFirst = 0; }
    } else if (resetToFirst) {
        g_settingSel = SelSkip(idxs, n, 0, 1);
        g_settingFirst = 0;
    } else {
        g_settingSel = SelSkip(idxs, n, g_settingSel, 1);
    }
}

static bool IsSwitch(const SettingItem& it) { return it.sec && it.lo == 0 && it.hi == 1 && it.step == 1; }

static int DetectComfortPreset()
{
    if (g_cfg.snapTurnDeg >= 25 && !g_cfg.cutscenes3D) return 0;   // Comfort
    if (g_cfg.snapTurnDeg == 0 && g_cfg.cutscenes3D) return 1;     // Standard
    return -1;                                                     // Custom
}

static std::wstring SettingSection(const SettingItem& it)
{
    std::wstring who = IKCharacter();
    if (!wcscmp(it.key, L"WeaponScale") && !who.empty()) return L"Character." + who;
    return it.sec;
}

static void LoadSettings()
{
    g_settingsWho = IKCharacter();
    for (int i = 0; i < kSettingCount; i++) {
        float v;
        if (!kSettings[i].sec) continue;
        bool got = IniFloats(SettingSection(kSettings[i]).c_str(), kSettings[i].key, &v, 1) == 1 ||
                   IniFloats(kSettings[i].sec, kSettings[i].key, &v, 1) == 1;
        g_settingValue[i] = got ? v : kSettings[i].def;
    }
    g_settingsLoaded = true;
}

// Camera placement (menu item): like Space Mover - with a grip held, moving the hand drags the world, so the camera
// moves the other way (forward/back, up/down; the head's heading is "forward"). Applied live; the right trigger
// keeps it (ini), B puts it back. Robot form: FirstPersonEyeForward/Height; vehicle: the driver's seat
// (VehicleEyeForward/Height) or the chase camera (ChaseDistance/Height), whichever is used.
static struct CamAdjust {
    bool active = false;
    int kind = 0;                 // 0 robot, 1 vehicle seat, 2 chase camera
    float orig[2] = {}, grabVal[2] = {};
    XrVector3f grabHand = {};
    int grabbing = -1;
    bool trigWas = true, bWas = true;
} g_cam;

static float* CamParams(int kind, int k)   // k 0: forward, 1: up (the chase camera's "forward" is its distance back)
{
    if (kind == 0) return k ? &g_cfg.eyeHeight : &g_cfg.eyeForward;
    if (kind == 1) return k ? &g_cfg.vehicleEyeHeight : &g_cfg.vehicleEyeForward;
    return k ? &g_cfg.chaseHeight : &g_cfg.chaseDistance;
}
static const wchar_t* kCamKeys[3][2] = { { L"FirstPersonEyeForward", L"FirstPersonEyeHeight" }, { L"VehicleEyeForward", L"VehicleEyeHeight" },
                                         { L"ChaseDistance", L"ChaseHeight" } };

bool VRCameraAdjusting() { return g_cam.active && g_setup.active; }
static DWORD g_camOnlyVehicleAt;   // the item was picked in robot form: says so for a moment

static void CameraAdjustStart()
{
    if (!IKPawnIsVehicle()) { g_camOnlyVehicleAt = GetTickCount(); return; }   // (the vehicle's camera only)
    g_cam = CamAdjust();
    g_cam.active = true;
    g_cam.kind = g_cfg.vehicleCamera ? 2 : 1;
    for (int k = 0; k < 2; k++) g_cam.orig[k] = *CamParams(g_cam.kind, k);
}

static void CameraAdjustUpdate(XrTime t, const XrPosef& head)
{
    CamAdjust& c = g_cam;
    float* p[2] = { CamParams(c.kind, 0), CamParams(c.kind, 1) };
    float sq[2] = { GetFloat(xr.grip[0]), GetFloat(xr.grip[1]) };
    if (c.grabbing >= 0 && sq[c.grabbing] < 0.35f) c.grabbing = -1;
    for (int h = 0; h < 2 && c.grabbing < 0; h++) {
        XrPosef hp;
        if (sq[h] > 0.6f && LocateHand(xr.gripSpace[h], t, hp)) {
            c.grabbing = h;
            c.grabHand = hp.position;
            c.grabVal[0] = *p[0];
            c.grabVal[1] = *p[1];
            VRHaptic(h, 0.4f, 0.04f);
        }
    }
    XrPosef hp;
    if (c.grabbing >= 0 && LocateHand(xr.gripSpace[c.grabbing], t, hp)) {
        XrVector3f f = Rotate(head.orientation, { 0, 0, -1 });
        float l = sqrtf(f.x * f.x + f.z * f.z);
        f = l > 1e-3f ? XrVector3f{ f.x / l, 0, f.z / l } : XrVector3f{ 0, 0, -1 };
        XrVector3f d = { hp.position.x - c.grabHand.x, hp.position.y - c.grabHand.y, hp.position.z - c.grabHand.z };
        float fwd = d.x * f.x + d.z * f.z, up = d.y, s = g_cfg.worldScale;
        // the hand pulls the world towards you = the camera goes forward (the chase camera: closer)
        *p[0] = c.grabVal[0] + (c.kind == 2 ? fwd : -fwd) * s;
        *p[1] = c.grabVal[1] - up * s;
        g_setup.dirty = true;
    }
    bool trig = GetFloat(xr.trigger[1]) > 0.7f, b = GetBool(xr.btn[kB]);
    if (trig && !c.trigWas) {
        for (int k = 0; k < 2; k++) IniWriteFloats(L"VR", kCamKeys[c.kind][k], p[k], 1);
        Log("vr: camera placement saved: %ls %.0f, %ls %.0f", kCamKeys[c.kind][0], *p[0], kCamKeys[c.kind][1], *p[1]);
        c.active = false;
        g_settingsLoaded = false;
        VRHaptic(1, 0.8f, 0.12f);
    } else if (b && !c.bWas) {
        for (int k = 0; k < 2; k++) *p[k] = c.orig[k];
        c.active = false;
        VRHaptic(1, 0.3f, 0.05f);
    }
    c.trigWas = trig;
    c.bWas = b;
    g_setup.dirty = true;
}

static void SettingChange(int i, int dir)
{
    const SettingItem& it = kSettings[i];
    if (IsHeader(it)) return;
    Log("vr: menu: %ls (%d)", it.key, dir);
    if (!it.sec) {
        if (!wcscmp(it.key, L"@preset")) {
            int cur = DetectComfortPreset();
            int nxt = (cur == 0) ? 1 : 0;
            std::wstring ini = IniPath();
            if (nxt == 0) {
                WritePrivateProfileStringW(L"Input", L"SnapTurnDegrees", L"30", ini.c_str());
                WritePrivateProfileStringW(L"VR", L"Cutscenes3D", L"0", ini.c_str());
                WritePrivateProfileStringW(L"VR", L"ImmersiveHeadRot", L"0", ini.c_str());
                WritePrivateProfileStringW(L"VR", L"ImmersiveVehicle", L"0", ini.c_str());
                g_settingNote = L"\x041F\x0440\x0435\x0441\x0435\x0442: \x041A\x041E\x041C\x0424\x041E\x0420\x0422 (\x0440\x044B\x0432\x043A\x0438 30\x00B0, \x043A\x0430\x0442\x0441\x0446\x0435\x043D\x044B \x043D\x0430 \x044D\x043A\x0440\x0430\x043D\x0435)";
                g_settingNoteEn = L"Preset: COMFORT (30 deg snap turn, screen cutscenes)";
                Log("vr: menu: comfort preset -> Comfort");
            } else {
                WritePrivateProfileStringW(L"Input", L"SnapTurnDegrees", L"0", ini.c_str());
                WritePrivateProfileStringW(L"VR", L"Cutscenes3D", L"1", ini.c_str());
                WritePrivateProfileStringW(L"VR", L"ImmersiveHeadRot", L"0", ini.c_str());
                WritePrivateProfileStringW(L"VR", L"ImmersiveVehicle", L"0", ini.c_str());
                g_settingNote = L"\x041F\x0440\x0435\x0441\x0435\x0442: \x0421\x0422\x0410\x041D\x0414\x0410\x0420\x0422 (\x043F\x043B\x0430\x0432\x043D\x044B\x0439 \x043F\x043E\x0432\x043E\x0440\x043E\x0442, 3D-\x043A\x0430\x0442\x0441\x0446\x0435\x043D\x044B)";
                g_settingNoteEn = L"Preset: STANDARD (smooth turn, 3D cutscenes)";
                Log("vr: menu: comfort preset -> Standard");
            }
            g_settingNoteAt = GetTickCount();
            ConfigReloadIfChanged();
            LoadSettings();
            VRHaptic(g_menuHand.load(), 0.5f, 0.06f);
            g_setup.dirty = true;
            return;
        }
        if (!wcscmp(it.key, L"@weapon")) {
            if (!CameraInGameplay()) {
                g_settingNote = L"\x041D\x0430\x0441\x0442\x0440\x043E\x0439\x043A\x0430 \x043E\x0440\x0443\x0436\x0438\x044F \x0434\x043E\x0441\x0442\x0443\x043F\x043D\x0430 \x0432\x043E \x0432\x0440\x0435\x043C\x044F \x0438\x0433\x0440\x044B";
                g_settingNoteEn = L"Weapon setup is available during gameplay";
                g_settingNoteAt = GetTickCount();
                VRHaptic(g_menuHand.load(), 0.2f, 0.12f);
                g_setup.dirty = true;
                return;
            }
            g_page = 0; g_setup.rightWas = g_setup.leftWas = g_setup.aWas = g_setup.bWas = true;
        } else if (!wcscmp(it.key, L"@tpose")) {
            g_tposeAt = GetTickCount() + 3000; g_tposeResult = 0;
        } else if (!wcscmp(it.key, L"@camera")) {
            if (!CameraInGameplay()) {
                g_settingNote = L"\x041A\x0430\x043C\x0435\x0440\x0430 \x043C\x0430\x0448\x0438\x043D\x044B \x0434\x043E\x0441\x0442\x0443\x043F\x043D\x0430 \x0432\x043E \x0432\x0440\x0435\x043C\x044F \x0438\x0433\x0440\x044B";
                g_settingNoteEn = L"Vehicle camera adjust is available during gameplay";
                g_settingNoteAt = GetTickCount();
                VRHaptic(g_menuHand.load(), 0.2f, 0.12f);
                g_setup.dirty = true;
                return;
            }
            CameraAdjustStart();
        } else if (!wcscmp(it.key, L"@lang")) {   // English <-> Russian, kept in the ini
            ConfigSetLanguage(g_cfg.english ? 2 : 1);
            g_wheel.dirty = true;
        } else if (!wcscmp(it.key, L"@controls")) {
            g_page = 2;
            VRHaptic(g_menuHand.load(), 0.35f, 0.03f);
            g_setup.dirty = true;
            return;
        } else if (!wcscmp(it.key, L"@net_status")) {
            NetUiRefreshServers();
        } else if (!wcscmp(it.key, L"@net_mode")) {
            NetUiStepMode(dir);
        } else if (!wcscmp(it.key, L"@net_map")) {
            NetUiStepMap(dir);
        } else if (!wcscmp(it.key, L"@net_boss_faction")) {
            NetHostOptions ho = NetGetHostOptions();
            ho.bossFaction = ho.bossFaction ? 0 : 1;
            NetSetHostOptions(ho);
        } else if (!wcscmp(it.key, L"@net_boss_select")) {
            NetHostOptions ho = NetGetHostOptions();
            ho.bossSelection = ho.bossSelection ? 0 : 1;
            NetSetHostOptions(ho);
        } else if (!wcscmp(it.key, L"@net_host")) {
            NetUiHost();
            g_netView = 2; g_settingSel = 0; g_settingFirst = 0;
            g_settingNote = L"\x0421\x0435\x0440\x0432\x0435\x0440 \x0437\x0430\x043F\x0443\x0449\x0435\x043D \x2014 \x0443\x043F\x0440\x0430\x0432\x043B\x044F\x0439\x0442\x0435 \x043A\x0430\x0440\x0442\x043E\x0439 \x0438 \x0440\x0435\x0436\x0438\x043C\x043E\x043C \x0437\x0434\x0435\x0441\x044C";
            g_settingNoteEn = L"Server created \x2014 manage mode & map here";
            g_settingNoteAt = GetTickCount();
        } else if (!wcscmp(it.key, L"@net_invite")) {
            NetUiInvite();
        } else if (!wcscmp(it.key, L"@net_direct")) {
            NetUiDirectJoin();
            SetupToggle();
            return;
        } else if (!wcscmp(it.key, L"@net_leave")) {
            NetUiLeave();
        } else if (!wcscmp(it.key, L"@exit")) {
            SetupToggle(); return;
        }
        VRHaptic(g_menuHand.load(), 0.4f, 0.04f);
        g_setup.dirty = true;
        return;
    }
    float& v = g_settingValue[i];
    if (IsSwitch(it)) v = v > 0.5f ? 0.0f : 1.0f;   // a switch: any press flips it
    else v = std::min(std::max(roundf((v + dir * it.step) / it.step) * it.step, it.lo), it.hi);
    if (it.key && !wcscmp(it.key, L"NetUseTcpDriver")) NetSetTcpDriver(v > 0.5f);
    wchar_t b[32];
    swprintf_s(b, it.step >= 1.0f ? L"%.0f" : L"%.2f", v);
    WritePrivateProfileStringW(SettingSection(it).c_str(), it.key, b, IniPath().c_str());
    ConfigFlushIni();
    ConfigReloadIfChanged();
    GfxRefreshIcons();
    VRHaptic(g_menuHand.load(), 0.2f, 0.02f);
    g_setup.dirty = true;
}

// T-pose: arms straight out to the sides, about shoulder height - the span between the controllers (palms) less the
// palms to the wrists gives the player's arm span, wrist to wrist
static void MeasureTPose(XrTime t, const XrPosef& head)
{
    XrPosef l, r;
    g_tposeResult = -1;
    if (LocateHand(xr.gripSpace[0], t, l) && LocateHand(xr.gripSpace[1], t, r)) {
        float dx = l.position.x - r.position.x, dy = l.position.y - r.position.y, dz = l.position.z - r.position.z;
        float d = sqrtf(dx * dx + dy * dy + dz * dz);
        float below0 = head.position.y - l.position.y, below1 = head.position.y - r.position.y;
        bool level = below0 > -0.15f && below0 < 0.6f && below1 > -0.15f && below1 < 0.6f && fabsf(dy) < 0.25f;
        Log("vr: T-pose: hands %.2f m apart, %.2f / %.2f m below the eyes", d, below0, below1);
        if (d > 1.0f && d < 2.6f && level) {
            float span = fminf(fmaxf(d, 1.05f), 2.30f);
            g_cfg.userArmSpan = span;
            float estEye = fminf(fmaxf((span + 0.14f) * 0.93f, 1.42f), 2.05f);
            float eye = 0.0f;
            XrSpaceLocation sl = { XR_TYPE_SPACE_LOCATION };
            if (xr.stageSpace && xr.viewSpace && XR_SUCCEEDED(xrLocateSpace(xr.viewSpace, xr.stageSpace, t, &sl)) &&
                (sl.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT))
                eye = sl.pose.position.y;
            Log("vr: T-pose: span %.2f m, STAGE eyes %.2f m", span, eye);
            if (eye >= 0.90f && eye <= 2.30f) {
                g_stageStandEyeY.store(eye);
            } else {
                eye = estEye;
            }
            g_cfg.userEyeHeight = eye;
            g_cfg.playerHeight = eye;
            IniWriteFloats(L"VR", L"PlayerHeight", &g_cfg.playerHeight, 1);
            IniWriteFloats(L"VR", L"UserEyeHeight", &g_cfg.userEyeHeight, 1);
            g_cfg.autoScale = 0;
            IniWriteFloats(L"VR", L"UserArmSpan", &g_cfg.userArmSpan, 1);
            WritePrivateProfileStringW(L"VR", L"AutoScale", L"0", IniPath().c_str());
            g_settingsLoaded = false;
            g_tposeResult = 1;
        }
    }
    VRHaptic(0, g_tposeResult > 0 ? 0.9f : 0.2f, g_tposeResult > 0 ? 0.25f : 0.05f);
    VRHaptic(1, g_tposeResult > 0 ? 0.9f : 0.2f, g_tposeResult > 0 ? 0.25f : 0.05f);
}

struct PanelHit {
    int hover = -1, hoverTab = -1, srvHover = -1, srvHoverCtrl = -1;
    bool hoverClose = false, srvHoverJoin = false;
};

static PanelHit HitTestSettingsPanel(int px, int py, bool isHosting, bool srvMode, bool mySrvMode,
                                     const NetUiState& netSt, int srvN, int tabN, int visRows, int rowTop, const int* idxs)
{
    PanelHit h;
    if (g_page == 2) {
        if (py >= 10 && py <= 46) {
            if (px >= (int)kPanelW - 122 && px <= (int)kPanelW - 20) h.hoverClose = true;
            else if (px >= (int)kPanelW - 252 && px <= (int)kPanelW - 130) h.hoverTab = 99;
        }
        return h;
    }
    if (py >= 10 && py <= 46 && px >= (int)kPanelW - 122 && px <= (int)kPanelW - 20) {
        h.hoverClose = true;
    } else if (py >= kMenuTabY && py < kMenuTabY + kMenuTabH && px >= 20 && px < (int)kPanelW - 20) {
        int tw = ((int)kPanelW - 40) / kMenuTabCount;
        int ti = (px - 20) / tw;
        if (ti >= 0 && ti < kMenuTabCount) h.hoverTab = ti;
    } else if (g_settingTab == kVRMenuNetTab && py >= kNetSubY && py <= kNetSubY + kNetSubH) {
        if (isHosting) {
            if (px >= 20 && px <= 146) h.srvHoverCtrl = 0;
            else if (px >= 150 && px <= 246) h.srvHoverCtrl = 1;
            else if (px >= 250 && px <= 356) h.srvHoverCtrl = 18;
            else if (srvMode) {
                if (px >= 364 && px <= 408) h.srvHoverCtrl = 2;
                else if (px >= 412 && px <= 474) h.srvHoverCtrl = 3;
                else if (px >= 478 && px <= 524) h.srvHoverCtrl = 4;
                else if (px >= 528 && px <= 572) h.srvHoverCtrl = 5;
                else if (px >= 578 && px <= 740) h.srvHoverCtrl = 6;
            }
        } else {
            if (px >= 20 && px <= 186) h.srvHoverCtrl = 0;
            else if (px >= 192 && px <= 346) h.srvHoverCtrl = 1;
            else if (srvMode) {
                if (px >= 362 && px <= 414) h.srvHoverCtrl = 2;
                else if (px >= 418 && px <= 484) h.srvHoverCtrl = 3;
                else if (px >= 488 && px <= 540) h.srvHoverCtrl = 4;
                else if (px >= 544 && px <= 590) h.srvHoverCtrl = 5;
                else if (px >= 600 && px <= 740) h.srvHoverCtrl = 6;
            }
        }
    } else if (mySrvMode) {
        if (py >= 228 && py <= 274) {
            if (px >= 340 && px <= 388) h.srvHoverCtrl = 11;
            else if (px >= 686 && px <= 734) h.srvHoverCtrl = 12;
            else if (px >= 20 && px <= 734) h.hover = 0;
        } else if (py >= 284 && py <= 330) {
            if (px >= 340 && px <= 388) h.srvHoverCtrl = 13;
            else if (px >= 686 && px <= 734) h.srvHoverCtrl = 14;
            else if (px >= 20 && px <= 734) h.hover = 1;
        } else if (py >= 346 && py <= 396) {
            if (px >= 20 && px <= 366) { h.srvHoverCtrl = 15; h.hover = 2; }
            else if (px >= 376 && px <= 554) { h.srvHoverCtrl = 16; h.hover = 3; }
            else if (px >= 564 && px <= 740) { h.srvHoverCtrl = 17; h.hover = 4; }
        }
    } else if (srvMode) {
        if (py >= kSrvTop && py < kSrvTop + kSrvVisRows * kSrvRowH && px >= 20 && px <= 734) {
            int r = (py - kSrvTop) / kSrvRowH;
            if (r >= 0 && r < kSrvVisRows && g_srvFirst + r < srvN) {
                h.srvHover = g_srvFirst + r;
                h.srvHoverJoin = (px >= 640 && px <= 728);
            }
        } else if (srvN == 0 && !netSt.busy && py >= 326 && py <= 364 && px >= 250 && px <= 510) {
            h.srvHoverCtrl = 10;
        } else if (py >= 448 && py <= 480) {
            if (px >= 468 && px <= 510) h.srvHoverCtrl = 7;
            else if (px >= 590 && px <= 632) h.srvHoverCtrl = 8;
            else if (px >= 640 && px <= 740) h.srvHoverCtrl = 9;
        }
    } else if (py >= rowTop && py < rowTop + visRows * kMenuRowH && px >= 16 && px <= (int)kPanelW - 16) {
        int row = (py - rowTop) / kMenuRowH;
        if (row >= 0 && row < visRows && g_settingFirst + row < tabN &&
            (mySrvMode || !IsHeader(kSettings[idxs[g_settingFirst + row]])))
            h.hover = g_settingFirst + row;
    }
    return h;
}

static void ApplyPanelHoverState(const PanelHit& h, bool pointerValid, bool wasValid, int ptrH, bool haptics)
{
    if (haptics && ((h.hoverTab >= 0 && h.hoverTab != g_settingHoverTab) || (h.hoverClose && !g_settingHoverClose) ||
        (h.hover >= 0 && h.hover != g_settingHover) || (h.srvHover >= 0 && h.srvHover != g_srvHover) ||
        (h.srvHoverCtrl >= 0 && h.srvHoverCtrl != g_srvHoverCtrl)))
        VRHaptic(ptrH, 0.14f, 0.015f);
    if (h.hover != g_settingHover || h.hoverTab != g_settingHoverTab || h.hoverClose != g_settingHoverClose ||
        h.srvHover != g_srvHover || h.srvHoverJoin != g_srvHoverJoin || h.srvHoverCtrl != g_srvHoverCtrl || pointerValid || wasValid) {
        g_settingHover = h.hover;
        g_settingHoverTab = h.hoverTab;
        g_settingHoverClose = h.hoverClose;
        g_srvHover = h.srvHover;
        g_srvHoverJoin = h.srvHoverJoin;
        g_srvHoverCtrl = h.srvHoverCtrl;
        g_setup.dirty = true;
    }
}

// Handles a primary click (VR trigger or flatscreen LMB) against the settings / ONLINE panel.
// Sets outCloseMenu = true when the menu should close immediately (Exit, Join, Direct IP).
static bool ApplyPanelClick(const PanelHit& h, int px, bool isHosting, bool srvMode, bool mySrvMode,
                            const std::vector<NetServerEntry>& srvs, int tabN, const int* idxs,
                            DWORD now, int ptrH, bool vrFeedback, bool& outCloseMenu)
{
    outCloseMenu = false;
    const int srvN = (int)srvs.size();
    if (h.hoverClose) {
        outCloseMenu = true;
        return true;
    } else if (g_page == 2) {
        if (h.hoverTab == 99) {
            g_page = 1;
            g_setup.dirty = true;
            if (vrFeedback) { VRHaptic(ptrH, 0.30f, 0.03f); VRSound(kSndTake); }
            return true;
        }
        return false;
    } else if (h.hoverTab >= 0 && h.hoverTab < kMenuTabCount) {
        g_settingTab = h.hoverTab;
        int tIdxs[kSettingCount];
        g_settingSel = SelSkip(tIdxs, TabItems(g_settingTab, tIdxs), 0, 1);
        g_settingFirst = 0;
        MaybeAutoRefreshServers(now);
        g_setup.dirty = true;
        if (vrFeedback) { VRHaptic(ptrH, 0.30f, 0.03f); VRSound(kSndTake); }
        return true;
    } else if (g_settingTab == kVRMenuNetTab && h.srvHoverCtrl >= 0) {
        if (h.srvHoverCtrl == 0) { g_netView = 0; MaybeAutoRefreshServers(now); }
        else if (h.srvHoverCtrl == 1 || h.srvHoverCtrl == 10) { g_netView = 1; g_settingSel = 0; g_settingFirst = 0; }
        else if (h.srvHoverCtrl == 18 && isHosting) { g_netView = 2; g_settingSel = 0; g_settingFirst = 0; }
        else if (h.srvHoverCtrl == 11 || h.srvHoverCtrl == 12) { NetUiStepMode(h.srvHoverCtrl == 12 ? 1 : -1); g_settingSel = 0; }
        else if (h.srvHoverCtrl == 13 || h.srvHoverCtrl == 14) { NetUiStepMap(h.srvHoverCtrl == 14 ? 1 : -1); g_settingSel = 1; }
        else if (h.srvHoverCtrl == 15) {
            NetUiUpdateServer(); g_settingSel = 2;
            g_settingNote = L"\x0421\x0435\x0440\x0432\x0435\x0440 \x043E\x0431\x043D\x043E\x0432\x043B\x0451\x043D (\x0440\x0435\x0436\x0438\x043C/\x043A\x0430\x0440\x0442\x0430 \x043F\x0440\x0438\x043C\x0435\x043D\x0435\x043D\x044B)";
            g_settingNoteEn = L"Server updated (mode & map applied)";
            g_settingNoteAt = now;
        } else if (h.srvHoverCtrl == 16) { NetUiInvite(); g_settingSel = 3; }
        else if (h.srvHoverCtrl == 17) { NetUiLeave(); g_netView = 0; g_settingSel = 0; }
        else if (h.srvHoverCtrl >= 2 && h.srvHoverCtrl <= 5) { NetUiSetServerFilter(h.srvHoverCtrl - 2); g_srvSel = 0; g_srvFirst = 0; }
        else if (h.srvHoverCtrl == 6) { g_lastSrvRefreshAt = now; NetUiRefreshServers(); }
        else if (h.srvHoverCtrl == 7) { g_srvFirst = std::max(0, g_srvFirst - kSrvVisRows); }
        else if (h.srvHoverCtrl == 8) { g_srvFirst = std::min(std::max(0, srvN - kSrvVisRows), g_srvFirst + kSrvVisRows); }
        else if (h.srvHoverCtrl == 9 && srvMode && g_srvSel >= 0 && g_srvSel < srvN) {
            if (NetUiConnectServer(srvs[g_srvSel].id)) {
                if (vrFeedback) VRHaptic(ptrH, 0.5f, 0.06f);
                outCloseMenu = true;
                return true;
            }
        }
        g_setup.dirty = true;
        if (vrFeedback) VRHaptic(ptrH, 0.30f, 0.03f);
        return true;
    } else if (srvMode && h.srvHover >= 0 && h.srvHover < srvN) {
        if (h.srvHoverJoin || h.srvHover == g_srvSel) {
            g_srvSel = h.srvHover;
            if (NetUiConnectServer(srvs[h.srvHover].id)) {
                if (vrFeedback) VRHaptic(ptrH, 0.5f, 0.06f);
                outCloseMenu = true;
                return true;
            }
        } else {
            g_srvSel = h.srvHover;
        }
        g_setup.dirty = true;
        if (vrFeedback) VRHaptic(ptrH, 0.25f, 0.025f);
        return true;
    } else if (mySrvMode && h.hover >= 0) {
        g_settingSel = h.hover;
        if (h.hover == 0) NetUiStepMode(1);
        else if (h.hover == 1) NetUiStepMap(1);
        g_setup.dirty = true;
        return true;
    } else if (!srvMode && !mySrvMode && h.hover >= 0 && h.hover < tabN && !IsHeader(kSettings[idxs[h.hover]])) {
        g_settingSel = h.hover;
        int gi = idxs[h.hover];
        const SettingItem& it = kSettings[gi];
        if (!it.sec || IsSwitch(it) || px >= kMenuValueX) {
            if (!vrFeedback && (!wcscmp(it.key, L"@net_direct") || !wcscmp(it.key, L"@exit"))) {
                if (!wcscmp(it.key, L"@net_direct")) NetUiDirectJoin();
                outCloseMenu = true;
                return true;
            }
            SettingChange(gi, px < kMenuValueX + 95 ? -1 : 1);
        } else {
            g_setup.dirty = true;
        }
        return true;
    }
    return false;
}

static void UpdateSettingsPage(XrTime t, const XrPosef& head, DWORD now)
{
    if (!g_settingsLoaded || g_settingsWho != IKCharacter()) LoadSettings();
    if (g_settingNote && (int)(now - g_settingNoteAt) > 4000) { g_settingNote = g_settingNoteEn = nullptr; g_setup.dirty = true; }
    static DWORD repeatAt, tposeShown;
    static int heldDir;
    static bool triggerWas = true, aWas = true, bWas = true;

    if (g_cam.active) { g_pointer.valid = false; CameraAdjustUpdate(t, head); triggerWas = true; return; }
    if (g_tposeAt) {
        if ((DWORD)(now / 1000) != tposeShown) { tposeShown = now / 1000; g_setup.dirty = true; }
        if ((int)(g_tposeAt - now) <= 0) { g_tposeAt = 0; MeasureTPose(t, head); g_setup.dirty = true; }
        return;
    }

    const bool isHosting = NetIsHostingServer();
    if (g_settingTab == kVRMenuNetTab && g_netView == 2 && !isHosting) g_netView = 0;
    const bool srvMode = (g_settingTab == kVRMenuNetTab && g_netView == 0);
    const bool mySrvMode = (g_settingTab == kVRMenuNetTab && g_netView == 2);
    const int rowTop = (g_settingTab == kVRMenuNetTab) ? kNetHostTop : kMenuTop;
    const int visRows = mySrvMode ? 5 : (g_settingTab == kVRMenuNetTab) ? kNetHostRows : kMenuRows;

    int idxs[kSettingCount];
    int tabN = mySrvMode ? 5 : TabItems(g_settingTab, idxs);
    if (g_settingSel >= tabN) g_settingSel = std::max(0, tabN - 1);
    if (!mySrvMode) g_settingSel = SelSkip(idxs, tabN, g_settingSel, 1);
    if (g_settingFirst > std::max(0, tabN - visRows)) g_settingFirst = std::max(0, tabN - visRows);

    NetUiState netSt;
    std::vector<NetServerEntry> srvs;
    int srvN = 0;
    if (srvMode) {
        netSt = NetGetUiState();
        srvs = FilterNetServers(netSt);
        srvN = (int)srvs.size();
        if (g_srvSel >= srvN) g_srvSel = std::max(0, srvN - 1);
        if (g_srvFirst > std::max(0, srvN - kSrvVisRows)) g_srvFirst = std::max(0, srvN - kSrvVisRows);
    }

    // Dual-hand ray onto the Cybertronian panel (front +Z faces player; kPanelW/1000 x kPanelH/1000 m)
    auto rayPanel = [&](int h, Pointer& out) -> bool {
        XrPosef aim;
        if (!xr.aimSpace[h] || !LocateHand(xr.aimSpace[h], t, aim)) return false;
        XrVector3f d = Rotate(aim.orientation, { 0, 0, -1 }), n = Rotate(g_setup.panel.orientation, { 0, 0, 1 });
        float den = d.x * n.x + d.y * n.y + d.z * n.z;
        const XrVector3f& c = g_setup.panel.position;
        if (den < -1e-3f) {
            float k = ((c.x - aim.position.x) * n.x + (c.y - aim.position.y) * n.y + (c.z - aim.position.z) * n.z) / den;
            XrVector3f hit = { aim.position.x + d.x * k, aim.position.y + d.y * k, aim.position.z + d.z * k };
            XrVector3f lp = Rotate(QuatConj(g_setup.panel.orientation), { hit.x - c.x, hit.y - c.y, hit.z - c.z });
            float u = lp.x / (kPanelW / 1000.0f) + 0.5f, v = 0.5f - lp.y / (kPanelH / 1000.0f);
            if (k > 0.05f && k < 5.0f && u > -0.04f && u < 1.04f && v > -0.04f && v < 1.04f) {
                out = { true, u, v, aim.position, hit };
                return true;
            }
        }
        return false;
    };
    bool was = g_pointer.valid;
    g_pointer.valid = false;
    int ptrH = g_menuHand.load();
    Pointer pHit = {};
    if (rayPanel(ptrH, pHit)) {
        g_pointer = pHit;
    } else if (rayPanel(ptrH ^ 1, pHit)) {
        ptrH ^= 1;
        g_menuHand = ptrH;
        g_pointer = pHit;
    }

    int px = g_pointer.valid ? (int)(g_pointer.u * kPanelW) : -1;
    int py = g_pointer.valid ? (int)(g_pointer.v * kPanelH) : -1;
    PanelHit hit = g_pointer.valid ? HitTestSettingsPanel(px, py, isHosting, srvMode, mySrvMode, netSt, srvN, tabN, visRows, rowTop, idxs) : PanelHit{};
    ApplyPanelHoverState(hit, g_pointer.valid, was, ptrH, true);

    bool trig = GetFloat(xr.trigger[ptrH]) > 0.7f || GetFloat(xr.trigger[ptrH ^ 1]) > 0.7f;
    bool bBtnNow = GetBool(xr.btn[kB]);
    bool aBtnNow = GetBool(xr.btn[kA]);
    if (g_setup.waitRelease) {
        // Require trigger, A, and B released plus 260 ms open guard so clicking "VR SETTINGS" never double-clicks row 0!
        triggerWas = true;
        aWas = true;
        bWas = true;
        if (!trig && !aBtnNow && !bBtnNow && (int)(now - g_setup.openGuardUntil) >= 0) {
            g_setup.waitRelease = false;
            triggerWas = false;
            aWas = false;
            bWas = false;
        }
        return;
    }
    if (trig && !triggerWas && g_pointer.valid) {
        bool closeMenu = false;
        ApplyPanelClick(hit, px, isHosting, srvMode, mySrvMode, srvs, tabN, idxs, now, ptrH, true, closeMenu);
        if (closeMenu) {
            SetupToggle();
            triggerWas = trig;
            return;
        }
    }
    triggerWas = trig;
    if (!g_setup.active) return;

    // B closes the menu cleanly; A activates the selected row; both triggers off-panel trigger instant T-pose
    bool b = GetBool(xr.btn[kB]);
    if (b && !bWas) { SetupToggle(); bWas = b; return; }
    bWas = b;
    bool a = GetBool(xr.btn[kA]);
    if (a && !aWas) {
        if (srvMode) {
            if (g_srvSel >= 0 && g_srvSel < srvN && NetUiConnectServer(srvs[g_srvSel].id)) {
                VRHaptic(ptrH, 0.5f, 0.06f); SetupToggle(); aWas = a; return;
            }
        } else if (mySrvMode) {
            if (g_settingSel == 0) NetUiStepMode(1);
            else if (g_settingSel == 1) NetUiStepMap(1);
            else if (g_settingSel == 2) { NetUiUpdateServer(); g_settingNote = L"\x0421\x0435\x0440\x0432\x0435\x0440 \x043E\x0431\x043D\x043E\x0432\x043B\x0451\x043D"; g_settingNoteEn = L"Server updated"; g_settingNoteAt = now; }
            else if (g_settingSel == 3) NetUiInvite();
            else if (g_settingSel == 4) { NetUiLeave(); g_netView = 0; g_settingSel = 0; }
            g_setup.dirty = true;
        } else if (g_settingSel >= 0 && g_settingSel < tabN && !IsHeader(kSettings[idxs[g_settingSel]])) {
            SettingChange(idxs[g_settingSel], 1);
        }
    }
    aWas = a;
    if (!g_setup.active) return;
    if (GetFloat(xr.trigger[0]) > 0.8f && GetFloat(xr.trigger[1]) > 0.8f && hit.hover < 0 && hit.hoverTab < 0 && !hit.hoverClose && hit.srvHover < 0 && hit.srvHoverCtrl < 0) {
        MeasureTPose(t, head); g_setup.dirty = true; triggerWas = true;
    }

    // Sticks: left up/down = pick, left left/right = adjust value/filter, right up/down = scroll, right left/right = switch tabs
    XrVector2f ls = GetStick(xr.stick[0]), rs = GetStick(xr.stick[1]);
    float th = 0.6f * std::min(std::max(g_cfg.stickOuterDeadzone, 0.4f), 1.0f);
    int dir = ls.y > th ? 1 : ls.y < -th ? 2 : ls.x > th ? 3 : ls.x < -th ? 4 :
              rs.y > th ? 5 : rs.y < -th ? 6 : rs.x > th ? 7 : rs.x < -th ? 8 : 0;
    if (!dir) { heldDir = 0; return; }
    if (dir == heldDir && now < repeatAt) return;
    repeatAt = now + (dir == heldDir ? 120 : 380);
    heldDir = dir;
    if (dir == 7 || dir == 8) {
        g_settingTab = (g_settingTab + (dir == 7 ? 1 : kMenuTabCount - 1)) % kMenuTabCount;
        int tIdxs[kSettingCount];
        g_settingSel = SelSkip(tIdxs, TabItems(g_settingTab, tIdxs), 0, 1);
        g_settingFirst = 0;
        MaybeAutoRefreshServers(now);
        VRHaptic(ptrH, 0.25f, 0.025f);
    } else if (srvMode) {
        if (dir == 1 && srvN > 0) g_srvSel = (g_srvSel + srvN - 1) % srvN;
        else if (dir == 2 && srvN > 0) g_srvSel = (g_srvSel + 1) % srvN;
        else if (dir == 3 || dir == 4) { NetUiSetServerFilter((netSt.serverFilter + (dir == 3 ? 1 : 3)) % 4); g_srvSel = 0; g_srvFirst = 0; }
        else if (dir == 5) g_srvFirst = std::max(g_srvFirst - 1, 0);
        else if (dir == 6) g_srvFirst = std::min(g_srvFirst + 1, std::max(srvN - kSrvVisRows, 0));
        if (dir <= 2) {
            if (g_srvSel < g_srvFirst) g_srvFirst = g_srvSel;
            if (g_srvSel >= g_srvFirst + kSrvVisRows) g_srvFirst = g_srvSel - kSrvVisRows + 1;
        }
    } else if (mySrvMode) {
        if (dir == 1) g_settingSel = (g_settingSel + 4) % 5;
        else if (dir == 2) g_settingSel = (g_settingSel + 1) % 5;
        else if (dir == 3 || dir == 4) {
            if (g_settingSel == 0) NetUiStepMode(dir == 3 ? 1 : -1);
            else if (g_settingSel == 1) NetUiStepMap(dir == 3 ? 1 : -1);
        }
    } else if (tabN > 0) {
        if (dir == 1) g_settingSel = SelSkip(idxs, tabN, (g_settingSel + tabN - 1) % tabN, -1);
        else if (dir == 2) g_settingSel = SelSkip(idxs, tabN, (g_settingSel + 1) % tabN, 1);
        else if (dir == 5) g_settingFirst = std::max(g_settingFirst - 1, 0);
        else if (dir == 6) g_settingFirst = std::min(g_settingFirst + 1, std::max(tabN - visRows, 0));
        else if (g_settingSel >= 0 && g_settingSel < tabN) {
            int gi = idxs[g_settingSel];
            if (!IsHeader(kSettings[gi]) && (kSettings[gi].sec || !wcscmp(kSettings[gi].key, L"@preset") ||
                !wcscmp(kSettings[gi].key, L"@lang") || !wcsncmp(kSettings[gi].key, L"@net_", 5)))
                SettingChange(gi, dir == 3 ? 1 : -1);
        }
        if (dir <= 2) SelInView(idxs, tabN, visRows);
    }
    g_setup.dirty = true;
}

// Cybertronian chamfered holographic VR settings & weapon setup panel (760x540).
static Chain g_panelChain;

static bool RenderPanelPixels(std::vector<uint32_t>& px, bool rgba)
{
    static uint32_t s_lastNetVer = 0;
    uint32_t curNetVer = NetUiVersion();
    if (g_page == 1 && g_settingTab == kVRMenuNetTab && curNetVer != s_lastNetVer) { s_lastNetVer = curNetVer; g_setup.dirty = true; }
    if (g_setup.dirty || px.empty()) {
        BITMAPINFO bi = {};
        bi.bmiHeader = { sizeof(BITMAPINFOHEADER), (LONG)kPanelW, -(LONG)kPanelH, 1, 32, BI_RGB };
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp) { DeleteDC(dc); return false; }
        HGDIOBJ oldBmp = SelectObject(dc, bmp);
        const int W = (int)kPanelW, H = (int)kPanelH, cut = 18;
        memset(bits, 0, (size_t)W * H * 4);
        auto drawChamfer = [&](int x0, int y0, int x1, int y1, int c, COLORREF fill, COLORREF border, int penW) {
            POINT pts[8] = {
                { x0 + c, y0 }, { x1 - c, y0 }, { x1, y0 + c }, { x1, y1 - c },
                { x1 - c, y1 }, { x0 + c, y1 }, { x0, y1 - c }, { x0, y0 + c }
            };
            HBRUSH br = CreateSolidBrush(fill);
            HPEN pn = penW > 0 ? CreatePen(PS_SOLID, penW, border) : (HPEN)GetStockObject(NULL_PEN);
            HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pn);
            Polygon(dc, pts, 8);
            SelectObject(dc, op); SelectObject(dc, ob);
            DeleteObject(br); if (penW > 0) DeleteObject(pn);
        };
        // Outer Cybertronian dark-slate holo shell + neon cyan border + amber corner brackets
        drawChamfer(2, 2, W - 3, H - 3, cut, RGB(8, 17, 26), RGB(40, 200, 255), 3);
        drawChamfer(7, 7, W - 8, H - 8, cut - 4, RGB(10, 20, 30), RGB(22, 72, 98), 1);
        {
            RECT hdr = { 12, 10, W - 12, 50 };
            HBRUSH hb = CreateSolidBrush(RGB(14, 30, 44));
            FillRect(dc, &hdr, hb); DeleteObject(hb);
            HPEN ap = CreatePen(PS_SOLID, 3, RGB(255, 145, 35));
            HGDIOBJ op = SelectObject(dc, ap);
            MoveToEx(dc, cut + 4, 4, nullptr); LineTo(dc, cut + 68, 4);
            MoveToEx(dc, W - cut - 68, 4, nullptr); LineTo(dc, W - cut - 4, 4);
            MoveToEx(dc, cut + 4, H - 5, nullptr); LineTo(dc, cut + 68, H - 5);
            MoveToEx(dc, W - cut - 68, H - 5, nullptr); LineTo(dc, W - cut - 4, H - 5);
            SelectObject(dc, op); DeleteObject(ap);
        }
        HFONT title = CreateFontW(-32, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        HFONT tabFont = CreateFontW(-21, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        HFONT body = CreateFontW(-23, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        HFONT smallF = CreateFontW(-19, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        HFONT tinyF = CreateFontW(-17, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        SetBkMode(dc, TRANSPARENT);
        HGDIOBJ oldFont = SelectObject(dc, title);
        wchar_t line[200];
        SetTextColor(dc, RGB(255, 165, 50));

        if (g_page == 1) {
            RECT rt = { 24, 13, W - 135, 48 };
            std::wstring who = IKCharacter();
            const wchar_t* hdr = Tr(L"\x041A\x0418\x0411\x0415\x0420\x0422\x0420\x041E\x041D  //  VR", L"CYBERTRON  //  VR");
            if (!who.empty()) swprintf_s(line, L"%ls  \x00B7  %ls", hdr, who.c_str());
            else wcscpy_s(line, hdr);
            DrawTextW(dc, line, -1, &rt, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

            // Top-right chamfered EXIT button
            drawChamfer(W - 122, 13, W - 20, 45, 7, g_settingHoverClose ? RGB(220, 62, 42) : RGB(42, 22, 26), RGB(255, 100, 72), 2);
            SelectObject(dc, tabFont);
            SetTextColor(dc, g_settingHoverClose ? RGB(255, 255, 255) : RGB(255, 165, 145));
            RECT rc = { W - 122, 15, W - 20, 44 };
            DrawTextW(dc, Tr(L"\x2715 \x0412\x042B\x0425\x041E\x0414", L"\x2715 EXIT"), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

            // Cybertronian category tabs (7 narrow tabs fit W-40 with tinyF)
            SelectObject(dc, tinyF);
            const int tw = (W - 40) / kMenuTabCount;
            for (int ti = 0; ti < kMenuTabCount; ti++) {
                const int tx0 = 20 + ti * tw, tx1 = tx0 + tw - 4;
                const bool act = (ti == g_settingTab), hov = (ti == g_settingHoverTab);
                COLORREF fill = act ? RGB(255, 140, 32) : hov ? RGB(26, 68, 92) : RGB(14, 32, 46);
                COLORREF brd  = act ? RGB(255, 210, 120) : hov ? RGB(80, 220, 255) : RGB(36, 118, 154);
                drawChamfer(tx0, kMenuTabY, tx1, kMenuTabY + kMenuTabH, 7, fill, brd, act ? 2 : 1);
                SetTextColor(dc, act ? RGB(18, 10, 4) : hov ? RGB(230, 250, 255) : RGB(135, 210, 238));
                RECT rtab = { tx0 + 2, kMenuTabY + 2, tx1 - 2, kMenuTabY + kMenuTabH - 2 };
                DrawTextW(dc, Tr(kMenuTabRu[ti], kMenuTabEn[ti]), -1, &rtab, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            }

            NetUiState netSt = (g_settingTab == kVRMenuNetTab) ? NetGetUiState() : NetUiState{};
            auto drawSubBtn = [&](int x0, int y0, int x1, int y1, const wchar_t* label, bool act, bool hov, COLORREF accBrd, COLORREF accFill, HFONT fnt) {
                COLORREF fCol = act ? accFill : hov ? RGB(26, 62, 82) : RGB(14, 30, 44);
                COLORREF bCol = act ? accBrd : hov ? RGB(90, 225, 255) : RGB(36, 108, 142);
                drawChamfer(x0, y0, x1, y1, 6, fCol, bCol, act ? 2 : 1);
                SelectObject(dc, fnt);
                SetTextColor(dc, act ? RGB(18, 10, 4) : hov ? RGB(238, 252, 255) : RGB(165, 224, 245));
                RECT rb = { x0 + 2, y0 + 1, x1 - 2, y1 - 1 };
                DrawTextW(dc, label, -1, &rb, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            };
            const bool isHosting = NetIsHostingServer();
            if (g_settingTab == kVRMenuNetTab && g_netView == 2 && !isHosting) g_netView = 0;
            if (g_settingTab == kVRMenuNetTab) {
                if (isHosting) {
                    drawSubBtn(20, kNetSubY, 146, kNetSubY + kNetSubH, Tr(L"\x0421\x0415\x0420\x0412\x0415\x0420\x042B", L"SERVERS"), g_netView == 0, g_srvHoverCtrl == 0, RGB(255, 210, 120), RGB(245, 145, 38), tinyF);
                    drawSubBtn(150, kNetSubY, 246, kNetSubY + kNetSubH, Tr(L"\x0421\x041E\x0417\x0414\x0410\x0422\x042C", L"HOST"), g_netView == 1, g_srvHoverCtrl == 1, RGB(255, 210, 120), RGB(245, 145, 38), tinyF);
                    drawSubBtn(250, kNetSubY, 356, kNetSubY + kNetSubH, Tr(L"\x041C\x041E\x0419 \x0421\x0415\x0420\x0412\x0415\x0420", L"MY SERVER"), g_netView == 2, g_srvHoverCtrl == 18, RGB(125, 245, 175), RGB(48, 196, 118), tinyF);
                    if (g_netView == 0) {
                        drawSubBtn(364, kNetSubY + 2, 408, kNetSubY + kNetSubH - 2, Tr(L"\x0412\x0421\x0415", L"ALL"), netSt.serverFilter == 0, g_srvHoverCtrl == 2, RGB(120, 240, 255), RGB(56, 200, 235), tinyF);
                        drawSubBtn(412, kNetSubY + 2, 474, kNetSubY + kNetSubH - 2, L"STEAM", netSt.serverFilter == 1, g_srvHoverCtrl == 3, RGB(120, 240, 255), RGB(56, 200, 235), tinyF);
                        drawSubBtn(478, kNetSubY + 2, 524, kNetSubY + kNetSubH - 2, L"LAN", netSt.serverFilter == 2, g_srvHoverCtrl == 4, RGB(125, 245, 175), RGB(72, 215, 130), tinyF);
                        drawSubBtn(528, kNetSubY + 2, 572, kNetSubY + kNetSubH - 2, L"IP", netSt.serverFilter == 3, g_srvHoverCtrl == 5, RGB(255, 205, 110), RGB(240, 160, 48), tinyF);
                        drawSubBtn(578, kNetSubY, 740, kNetSubY + kNetSubH, netSt.busy ? Tr(L"\x041F\x041E\x0418\x0421\x041A...", L"SCANNING...") : Tr(L"\x041E\x0411\x041D\x041E\x0412\x0418\x0422\x042C", L"REFRESH"), false, g_srvHoverCtrl == 6, RGB(90, 240, 255), RGB(34, 165, 200), tinyF);
                    } else {
                        drawChamfer(364, kNetSubY + 2, 740, kNetSubY + kNetSubH - 2, 6, RGB(12, 26, 38), RGB(32, 92, 122), 1);
                        SelectObject(dc, tinyF);
                        SetTextColor(dc, netSt.bridgeOnline ? RGB(100, 240, 255) : RGB(255, 196, 105));
                        wchar_t sb[128];
                        if (netSt.bridgeOnline) swprintf_s(sb, L"Steam 480 \x00B7 %S \x00B7 %S (%d/%d)", netSt.steamName.empty() ? "VR" : netSt.steamName.c_str(), netSt.role.c_str(), netSt.members, netSt.maxMembers);
                        else wcscpy_s(sb, Tr(L"LAN UDP 7777 (\x0431\x0435\x0437 Steam Bridge)", L"LAN UDP 7777 (offline Steam)"));
                        RECT rs = { 370, kNetSubY + 2, 732, kNetSubY + kNetSubH - 2 };
                        DrawTextW(dc, sb, -1, &rs, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                    }
                } else {
                    drawSubBtn(20, kNetSubY, 186, kNetSubY + kNetSubH, Tr(L"\x0421\x041F\x0418\x0421\x041E\x041A \x0421\x0415\x0420\x0412\x0415\x0420\x041E\x0412", L"SERVER LIST"), g_netView == 0, g_srvHoverCtrl == 0, RGB(255, 210, 120), RGB(245, 145, 38), tinyF);
                    drawSubBtn(192, kNetSubY, 346, kNetSubY + kNetSubH, Tr(L"\x0421\x041E\x0417\x0414\x0410\x0422\x042C \x0418\x0413\x0420\x0423", L"HOST / SETUP"), g_netView == 1, g_srvHoverCtrl == 1, RGB(255, 210, 120), RGB(245, 145, 38), tinyF);
                    if (g_netView == 0) {
                        drawSubBtn(362, kNetSubY + 2, 414, kNetSubY + kNetSubH - 2, Tr(L"\x0412\x0421\x0415", L"ALL"), netSt.serverFilter == 0, g_srvHoverCtrl == 2, RGB(120, 240, 255), RGB(56, 200, 235), tinyF);
                        drawSubBtn(418, kNetSubY + 2, 484, kNetSubY + kNetSubH - 2, L"STEAM", netSt.serverFilter == 1, g_srvHoverCtrl == 3, RGB(120, 240, 255), RGB(56, 200, 235), tinyF);
                        drawSubBtn(488, kNetSubY + 2, 540, kNetSubY + kNetSubH - 2, L"LAN", netSt.serverFilter == 2, g_srvHoverCtrl == 4, RGB(125, 245, 175), RGB(72, 215, 130), tinyF);
                        drawSubBtn(544, kNetSubY + 2, 590, kNetSubY + kNetSubH - 2, L"IP", netSt.serverFilter == 3, g_srvHoverCtrl == 5, RGB(255, 205, 110), RGB(240, 160, 48), tinyF);
                        drawSubBtn(600, kNetSubY, 740, kNetSubY + kNetSubH, netSt.busy ? Tr(L"\x041F\x041E\x0418\x0421\x041A...", L"SCANNING...") : Tr(L"\x041E\x0411\x041D\x041E\x0412\x0418\x0422\x042C", L"REFRESH"), false, g_srvHoverCtrl == 6, RGB(90, 240, 255), RGB(34, 165, 200), tinyF);
                    } else {
                        drawChamfer(362, kNetSubY + 2, 740, kNetSubY + kNetSubH - 2, 6, RGB(12, 26, 38), RGB(32, 92, 122), 1);
                        SelectObject(dc, tinyF);
                        SetTextColor(dc, netSt.bridgeOnline ? RGB(100, 240, 255) : RGB(255, 196, 105));
                        wchar_t sb[128];
                        if (netSt.bridgeOnline) swprintf_s(sb, L"Steam 480 \x00B7 %S \x00B7 %S (%d/%d)", netSt.steamName.empty() ? "VR" : netSt.steamName.c_str(), netSt.role.c_str(), netSt.members, netSt.maxMembers);
                        else wcscpy_s(sb, Tr(L"LAN UDP 7777 (\x0431\x0435\x0437 Steam Bridge)", L"LAN UDP 7777 (offline Steam)"));
                        RECT rs = { 370, kNetSubY + 2, 732, kNetSubY + kNetSubH - 2 };
                        DrawTextW(dc, sb, -1, &rs, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                    }
                }
            }

            if (g_settingTab == kVRMenuNetTab && g_netView == 0) {
                std::vector<NetServerEntry> srvs = FilterNetServers(netSt);
                const int srvN = (int)srvs.size();
                if (g_srvSel >= srvN) g_srvSel = std::max(0, srvN - 1);
                if (g_srvFirst > std::max(0, srvN - kSrvVisRows)) g_srvFirst = std::max(0, srvN - kSrvVisRows);
                drawChamfer(20, kSrvHdrY, W - 26, kSrvHdrY + kSrvHdrH, 4, RGB(14, 34, 48), RGB(32, 98, 128), 1);
                SelectObject(dc, tinyF);
                SetTextColor(dc, RGB(130, 212, 238));
                RECT ch1 = { 28, kSrvHdrY, 84, kSrvHdrY + kSrvHdrH }, ch2 = { 92, kSrvHdrY, 272, kSrvHdrY + kSrvHdrH };
                RECT ch3 = { 278, kSrvHdrY, 494, kSrvHdrY + kSrvHdrH }, ch4 = { 500, kSrvHdrY, 564, kSrvHdrY + kSrvHdrH }, ch5 = { 568, kSrvHdrY, 632, kSrvHdrY + kSrvHdrH };
                DrawTextW(dc, Tr(L"\x0422\x0418\x041F", L"SRC"), -1, &ch1, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                DrawTextW(dc, Tr(L"\x0421\x0415\x0420\x0412\x0415\x0420 / \x0425\x041E\x0421\x0422", L"SERVER / HOST"), -1, &ch2, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                DrawTextW(dc, Tr(L"\x0420\x0415\x0416\x0418\x041C \x0418 \x041A\x0410\x0420\x0422\x0410", L"MODE & MAP"), -1, &ch3, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                DrawTextW(dc, Tr(L"\x0418\x0413\x0420.", L"PLR"), -1, &ch4, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                DrawTextW(dc, Tr(L"\x041F\x0418\x041D\x0413", L"PING"), -1, &ch5, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                if (srvN == 0) {
                    drawChamfer(24, kSrvTop + 12, W - 26, kSrvTop + 216, 10, RGB(11, 22, 34), RGB(26, 74, 98), 1);
                    SelectObject(dc, body);
                    SetTextColor(dc, netSt.busy ? RGB(95, 228, 255) : RGB(195, 224, 240));
                    RECT re = { 44, kSrvTop + 56, W - 44, kSrvTop + 122 };
                    DrawTextW(dc, netSt.busy
                        ? Tr(L"\x041F\x043E\x0438\x0441\x043A \x0441\x0435\x0440\x0432\x0435\x0440\x043E\x0432 Steam Spacewar, LAN \x0438 IP...", L"Scanning Steam Spacewar, LAN and saved IPs...")
                        : Tr(L"\x0421\x0435\x0440\x0432\x0435\x0440\x044B \x043D\x0435 \x043D\x0430\x0439\x0434\x0435\x043D\x044B \x2014 \x043D\x0430\x0436\x043C\x0438\x0442\x0435 \x00AB\x041E\x0431\x043D\x043E\x0432\x0438\x0442\x044C\x00BB \x0438\x043B\x0438 \x00AB\x0421\x043E\x0437\x0434\x0430\x0442\x044C \x0438\x0433\x0440\x0443\x00BB", L"No servers found \x2014 click Refresh or Host Game"),
                        -1, &re, DT_CENTER | DT_WORDBREAK);
                    if (!netSt.busy) {
                        bool hovCta = (g_srvHoverCtrl == 10);
                        drawChamfer(250, 326, 510, 364, 7, hovCta ? RGB(255, 145, 38) : RGB(24, 62, 84), RGB(255, 180, 75), hovCta ? 2 : 1);
                        SelectObject(dc, tabFont);
                        SetTextColor(dc, hovCta ? RGB(18, 10, 4) : RGB(255, 222, 165));
                        RECT rcta = { 250, 326, 510, 364 };
                        DrawTextW(dc, Tr(L"+ \x0421\x041E\x0417\x0414\x0410\x0422\x042C \x0421\x0415\x0420\x0412\x0415\x0420", L"+ HOST SERVER"), -1, &rcta, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    }
                } else {
                    for (int vis = 0; vis < kSrvVisRows && (g_srvFirst + vis) < srvN; ++vis) {
                        const int si = g_srvFirst + vis;
                        const NetServerEntry& srv = srvs[si];
                        const int ry0 = kSrvTop + vis * kSrvRowH, ry1 = ry0 + kSrvRowH - 4;
                        const bool sel = (si == g_srvSel), hot = (si == g_srvHover);
                        drawChamfer(20, ry0, W - 26, ry1, 6, sel ? RGB(34, 60, 78) : hot ? RGB(20, 44, 60) : (vis & 1 ? RGB(13, 25, 36) : RGB(10, 20, 30)),
                                    sel ? RGB(255, 148, 42) : hot ? RGB(56, 195, 240) : RGB(18, 46, 64), sel ? 2 : 1);
                        COLORREF bFill = srv.source == kSrvLan ? RGB(18, 92, 56) : srv.source == kSrvSaved ? RGB(98, 62, 18) : RGB(16, 86, 118);
                        COLORREF bBrd  = srv.source == kSrvLan ? RGB(85, 235, 145) : srv.source == kSrvSaved ? RGB(255, 175, 65) : RGB(64, 225, 255);
                        drawChamfer(28, ry0 + 4, 84, ry1 - 4, 5, bFill, bBrd, 1);
                        SelectObject(dc, tinyF);
                        SetTextColor(dc, RGB(225, 252, 255));
                        RECT rbd = { 28, ry0 + 4, 84, ry1 - 4 };
                        DrawTextW(dc, srv.source == kSrvLan ? L"LAN" : srv.source == kSrvSaved ? L"IP" : L"STEAM", -1, &rbd, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                        SelectObject(dc, smallF);
                        SetTextColor(dc, sel ? RGB(255, 248, 228) : RGB(215, 244, 255));
                        std::wstring sName(srv.name.begin(), srv.name.end());
                        if (srv.isLocalSelf) sName += Tr(L" (\x0412\x044B)", L" (You)");
                        RECT rnm = { 92, ry0 + 2, 272, ry1 - 2 };
                        DrawTextW(dc, sName.c_str(), -1, &rnm, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                        std::wstring mmTxt = NetFormatServerModeMap(srv.mode, srv.map, srv.address, g_cfg.english != 0);
                        const bool noMap = !srv.map.empty() && srv.map != "?" && !NetHasMapPackage(srv.map.c_str());
                        SetTextColor(dc, noMap ? RGB(255, 130, 95) : srv.online ? RGB(155, 222, 245) : RGB(150, 172, 188));
                        RECT rmm = { 278, ry0 + 2, 494, ry1 - 2 };
                        DrawTextW(dc, mmTxt.c_str(), -1, &rmm, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                        wchar_t pBuf[24] = L"--";
                        if (srv.maxPlayers > 0) swprintf_s(pBuf, L"%d/%d", srv.players, srv.maxPlayers);
                        RECT rpl = { 500, ry0 + 2, 564, ry1 - 2 };
                        DrawTextW(dc, pBuf, -1, &rpl, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                        wchar_t pgBuf[24];
                        if (srv.pingMs >= 0) swprintf_s(pgBuf, g_cfg.english ? L"%d ms" : L"%d \x043C\x0441", srv.pingMs);
                        else wcscpy_s(pgBuf, srv.source == kSrvSteam ? L"P2P" : L"IP");
                        RECT rpg = { 568, ry0 + 2, 632, ry1 - 2 };
                        DrawTextW(dc, pgBuf, -1, &rpg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                        const bool hotJoin = (hot && g_srvHoverJoin), selfSteam = (srv.source == kSrvSteam && srv.isLocalSelf), dimBtn = selfSteam || noMap;
                        drawChamfer(640, ry0 + 3, 728, ry1 - 3, 5, dimBtn ? RGB(26, 40, 52) : hotJoin ? RGB(255, 165, 52) : sel ? RGB(230, 128, 28) : RGB(24, 86, 114),
                                    dimBtn ? RGB(64, 92, 112) : RGB(255, 200, 105), hotJoin && !dimBtn ? 2 : 1);
                        SelectObject(dc, tinyF);
                        SetTextColor(dc, dimBtn ? RGB(135, 160, 178) : (hotJoin || sel) ? RGB(18, 10, 4) : RGB(220, 250, 255));
                        RECT rjn = { 640, ry0 + 3, 728, ry1 - 3 };
                        DrawTextW(dc, noMap ? Tr(L"\x041D\x0415\x0422 \x041A\x0410\x0420\x0422\x042B", L"NO MAP")
                                            : selfSteam ? Tr(L"\x0425\x041E\x0421\x0422", L"HOST")
                                            : Tr(L"\x0412\x041E\x0419\x0422\x0418", L"JOIN"),
                                  -1, &rjn, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    }
                }
                drawChamfer(20, 448, 460, 480, 6, RGB(11, 24, 36), RGB(26, 78, 106), 1);
                SelectObject(dc, tinyF);
                SetTextColor(dc, RGB(155, 218, 240));
                wchar_t infoBuf[160];
                swprintf_s(infoBuf, L"Steam: %d  \x00B7  LAN: %d  \x00B7  IP: %d  (twfcvr_servers.txt)", netSt.countSteam, netSt.countLan, netSt.countSaved);
                RECT rinf = { 28, 448, 452, 480 };
                DrawTextW(dc, infoBuf, -1, &rinf, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                drawSubBtn(468, 448, 510, 480, L"\x25B2", false, g_srvHoverCtrl == 7, RGB(90, 225, 255), RGB(34, 150, 190), tinyF);
                wchar_t pgRange[32];
                if (srvN == 0) wcscpy_s(pgRange, L"0 / 0");
                else swprintf_s(pgRange, L"%d-%d / %d", g_srvFirst + 1, std::min(g_srvFirst + kSrvVisRows, srvN), srvN);
                SetTextColor(dc, RGB(170, 225, 245));
                RECT rpr = { 514, 448, 586, 480 };
                DrawTextW(dc, pgRange, -1, &rpr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                drawSubBtn(590, 448, 632, 480, L"\x25BC", false, g_srvHoverCtrl == 8, RGB(90, 225, 255), RGB(34, 150, 190), tinyF);
                drawSubBtn(640, 448, 740, 480, Tr(L"\x0412\x041E\x0419\x0422\x0418", L"JOIN"), srvN > 0, g_srvHoverCtrl == 9, RGB(255, 200, 100), RGB(235, 132, 30), tinyF);
                SelectObject(dc, smallF);
                RECT rh = { 24, 492, W - 24, 518 };
                SetTextColor(dc, g_settingNote ? RGB(255, 196, 90) : RGB(120, 235, 255));
                DrawTextW(dc, g_settingNote ? Tr(g_settingNote, g_settingNoteEn) : Tr(netSt.noteRu.c_str(), netSt.noteEn.c_str()), -1, &rh, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
            } else if (g_settingTab == kVRMenuNetTab && g_netView == 2) {
                drawChamfer(20, 148, W - 26, 216, 8, RGB(12, 32, 42), RGB(56, 205, 145), 2);
                SelectObject(dc, tabFont);
                SetTextColor(dc, RGB(115, 248, 175));
                wchar_t hdrTxt[160];
                if (netSt.lobbyId) swprintf_s(hdrTxt, L"STEAM LOBBY #%llu  \x00B7  %d / %d", (unsigned long long)netSt.lobbyId, netSt.members, netSt.maxMembers);
                else swprintf_s(hdrTxt, L"LAN LISTEN :%d  \x00B7  %d / %d", g_cfg.netGamePort, netSt.members, netSt.maxMembers);
                RECT rsh = { 34, 154, W - 36, 184 };
                DrawTextW(dc, hdrTxt, -1, &rsh, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                std::string curUrl = NetGetCurrentHostUrl();
                std::wstring wUrl(curUrl.begin(), curUrl.end());
                SelectObject(dc, smallF);
                SetTextColor(dc, RGB(180, 232, 248));
                RECT rsu = { 34, 184, W - 36, 212 };
                DrawTextW(dc, wUrl.empty() ? L"-" : wUrl.c_str(), -1, &rsu, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                auto drawSelRow = [&](int ry, const wchar_t* lbl, const std::wstring& val, bool selRow, int leftCtrl, int rightCtrl) {
                    drawChamfer(20, ry, W - 26, ry + 46, 7, selRow ? RGB(34, 58, 76) : RGB(13, 26, 38), selRow ? RGB(255, 148, 42) : RGB(28, 78, 104), selRow ? 2 : 1);
                    SelectObject(dc, body); SetTextColor(dc, selRow ? RGB(255, 242, 218) : RGB(180, 230, 248));
                    RECT rl = { 36, ry + 4, 332, ry + 42 }; DrawTextW(dc, lbl, -1, &rl, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                    drawSubBtn(340, ry + 5, 388, ry + 41, L"\x25C2", false, g_srvHoverCtrl == leftCtrl, RGB(90, 225, 255), RGB(34, 150, 190), body);
                    drawChamfer(394, ry + 5, 680, ry + 41, 5, RGB(10, 22, 34), RGB(38, 110, 142), 1);
                    SelectObject(dc, smallF); SetTextColor(dc, RGB(242, 252, 255));
                    RECT rv = { 400, ry + 5, 674, ry + 41 }; DrawTextW(dc, val.c_str(), -1, &rv, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                    drawSubBtn(686, ry + 5, 734, ry + 41, L"\x25B8", false, g_srvHoverCtrl == rightCtrl, RGB(90, 225, 255), RGB(34, 150, 190), body);
                };
                drawSelRow(228, Tr(L"\x0420\x0435\x0436\x0438\x043C \x0441\x0435\x0440\x0432\x0435\x0440\x0430", L"Server mode"), NetModeLabel(netSt.selMode, g_cfg.english != 0), g_settingSel == 0, 11, 12);
                drawSelRow(284, Tr(L"\x041A\x0430\x0440\x0442\x0430 / \x0413\x043B\x0430\x0432\x0430", L"Map / Chapter"), NetMapLabel(netSt.selMode, netSt.selMap, g_cfg.english != 0), g_settingSel == 1, 13, 14);
                drawSubBtn(20, 346, 366, 396, Tr(L"\x041F\x0420\x0418\x041C\x0415\x041D\x0418\x0422\x042C / \x041E\x0411\x041D\x041E\x0412\x0418\x0422\x042C", L"APPLY / UPDATE"), g_settingSel == 2, g_srvHoverCtrl == 15, RGB(125, 250, 175), RGB(40, 188, 108), tabFont);
                drawSubBtn(376, 346, 554, 396, Tr(L"\x041F\x0420\x0418\x0413\x041B\x0410\x0421\x0418\x0422\x042C", L"INVITE STEAM"), g_settingSel == 3, g_srvHoverCtrl == 16, RGB(90, 225, 255), RGB(34, 150, 190), tabFont);
                drawSubBtn(564, 346, 740, 396, Tr(L"\x041E\x0421\x0422\x0410\x041D\x041E\x0412\x0418\x0422\x042C", L"STOP SERVER"), g_settingSel == 4, g_srvHoverCtrl == 17, RGB(255, 110, 90), RGB(210, 56, 44), tabFont);
                SelectObject(dc, smallF);
                RECT rh = { 24, 468, W - 24, 496 };
                SetTextColor(dc, g_settingNote ? RGB(255, 196, 90) : RGB(120, 235, 255));
                DrawTextW(dc, g_settingNote ? Tr(g_settingNote, g_settingNoteEn) : Tr(netSt.noteRu.c_str(), netSt.noteEn.c_str()), -1, &rh, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
            } else {
            SelectObject(dc, body);
            if (!g_settingsLoaded || g_settingsWho != IKCharacter()) LoadSettings();
            int idxs[kSettingCount];
            int tabN = TabItems(g_settingTab, idxs);
            const int rowTop = (g_settingTab == kVRMenuNetTab) ? kNetHostTop : kMenuTop;
            const int visRows = (g_settingTab == kVRMenuNetTab) ? kNetHostRows : kMenuRows;
            int y = rowTop;
            for (int r = g_settingFirst; r < g_settingFirst + visRows && r < tabN; r++) {
                const int gi = idxs[r];
                const SettingItem& it = kSettings[gi];
                if (IsHeader(it)) {
                    SelectObject(dc, tabFont);
                    SetTextColor(dc, RGB(255, 172, 64));
                    const wchar_t* ht = Tr(it.label, it.en);
                    RECT rt = { 30, y + 4, W - 26, y + kMenuRowH - 3 };
                    DrawTextW(dc, ht, -1, &rt, DT_LEFT | DT_BOTTOM | DT_SINGLELINE);
                    SIZE ts = {};
                    GetTextExtentPoint32W(dc, ht, (int)wcslen(ht), &ts);
                    RECT rule = { 30 + ts.cx + 12, y + kMenuRowH - 14, W - 26, y + kMenuRowH - 12 };
                    HBRUSH rb = CreateSolidBrush(RGB(150, 92, 30));
                    if (rule.right > rule.left) FillRect(dc, &rule, rb);
                    DeleteObject(rb);
                    SelectObject(dc, body);
                    y += kMenuRowH;
                    continue;
                }
                const bool sel = (r == g_settingSel), hot = (r == g_settingHover);
                COLORREF rFill = sel ? RGB(42, 68, 84) : hot ? RGB(22, 46, 62) : (r & 1 ? RGB(13, 25, 36) : RGB(10, 20, 30));
                COLORREF rBrd  = sel ? RGB(255, 148, 42) : hot ? RGB(56, 195, 240) : RGB(18, 42, 58);
                drawChamfer(20, y, W - 26, y + kMenuRowH - 4, 6, rFill, rBrd, sel ? 2 : 1);
                if (sel) {
                    RECT bar = { 21, y + 3, 27, y + kMenuRowH - 7 };
                    HBRUSH ab = CreateSolidBrush(RGB(255, 148, 42));
                    FillRect(dc, &bar, ab); DeleteObject(ab);
                }
                SetTextColor(dc, sel ? RGB(255, 245, 225) : !it.sec ? RGB(255, 198, 110) : RGB(175, 232, 250));
                RECT rl = { 36, y + 3, kMenuValueX - 10, y + kMenuRowH - 6 };
                DrawTextW(dc, Tr(it.label, it.en), -1, &rl, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                const int vx0 = kMenuValueX, vx1 = W - 38, vy0 = y + 4, vy1 = y + kMenuRowH - 8;
                if (!it.sec) {
                    std::wstring actDyn;
                    const wchar_t* actTxt = Tr(L"\x041E\x0422\x041A\x0420\x042B\x0422\x042C  \x25B8", L"OPEN  \x25B8");
                    if (!wcscmp(it.key, L"@preset")) {
                        int pr = DetectComfortPreset();
                        if (pr == 0) actTxt = Tr(L"\x041A\x041E\x041C\x0424\x041E\x0420\x0422", L"COMFORT");
                        else if (pr == 1) actTxt = Tr(L"\x0421\x0422\x0410\x041D\x0414\x0410\x0420\x0422", L"STANDARD");
                        else actTxt = Tr(L"\x0421\x0412\x041E\x0419", L"CUSTOM");
                    } else if (!wcscmp(it.key, L"@lang")) {
                        actTxt = g_cfg.english ? L"ENGLISH" : L"\x0420\x0423\x0421\x0421\x041A\x0418\x0419";
                    } else if (!wcscmp(it.key, L"@net_mode")) {
                        actDyn = L"\x25C2 " + NetModeLabel(netSt.selMode, g_cfg.english != 0) + L" \x25B8";
                        actTxt = actDyn.c_str();
                    } else if (!wcscmp(it.key, L"@net_map")) {
                        actDyn = L"\x25C2 " + NetMapLabel(netSt.selMode, netSt.selMap, g_cfg.english != 0) + L" \x25B8";
                        actTxt = actDyn.c_str();
                    } else if (!wcscmp(it.key, L"@net_boss_faction")) {
                        const NetHostOptions ho = NetGetHostOptions();
                        actTxt = ho.bossFaction
                            ? Tr(L"\x25C2 \x0410\x0432\x0442\x043E\x0431\x043E\x0442 vs \x0414\x0435\x0441. \x25B8", L"\x25C2 Autobot vs Dec. \x25B8")
                            : Tr(L"\x25C2 \x0414\x0435\x0441\x0435\x043F\x0442. vs \x0410\x0432\x0442. \x25B8", L"\x25C2 Decept. vs Aut. \x25B8");
                    } else if (!wcscmp(it.key, L"@net_boss_select")) {
                        const NetHostOptions ho = NetGetHostOptions();
                        actTxt = ho.bossSelection
                            ? Tr(L"\x25C2 \x0420\x043E\x0442\x0430\x0446\x0438\x044F \x0431\x043E\x0441\x0441\x0430 \x25B8", L"\x25C2 Boss Rotation \x25B8")
                            : Tr(L"\x25C2 \x0412\x0441\x0435\x0433\x0434\x0430 \x0445\x043E\x0441\x0442 \x25B8", L"\x25C2 Always Host \x25B8");
                    } else if (!wcscmp(it.key, L"@net_status")) {
                        actTxt = netSt.bridgeOnline ? L"STEAM 480 OK" : L"LAN :7777";
                    } else if (!wcscmp(it.key, L"@net_host")) {
                        actTxt = Tr(L"\x0417\x0410\x041F\x0423\x0421\x0422\x0418\x0422\x042C", L"LAUNCH");
                    } else if (!wcscmp(it.key, L"@net_direct")) {
                        actDyn.assign(g_cfg.netDirectAddr, g_cfg.netDirectAddr + strlen(g_cfg.netDirectAddr));
                        actTxt = actDyn.c_str();
                    }
                    drawChamfer(vx0 - 20, vy0, vx1, vy1, 5, sel ? RGB(255, 140, 32) : RGB(34, 52, 66), RGB(255, 170, 72), 1);
                    SelectObject(dc, tinyF);
                    SetTextColor(dc, sel ? RGB(18, 10, 4) : RGB(255, 215, 140));
                    RECT rv = { vx0 - 16, vy0, vx1 - 4, vy1 };
                    DrawTextW(dc, actTxt, -1, &rv, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                    SelectObject(dc, body);
                } else if (IsSwitch(it)) {
                    const bool on = g_settingValue[gi] > 0.5f;
                    drawChamfer(vx0 + 62, vy0, vx1, vy1, 6, on ? RGB(18, 128, 152) : RGB(24, 34, 44), on ? RGB(64, 235, 255) : RGB(70, 96, 112), 1);
                    RECT knob = on ? RECT{ vx1 - 24, vy0 + 3, vx1 - 5, vy1 - 3 } : RECT{ vx0 + 67, vy0 + 3, vx0 + 86, vy1 - 3 };
                    HBRUSH kb = CreateSolidBrush(on ? RGB(150, 255, 255) : RGB(96, 122, 138));
                    FillRect(dc, &knob, kb); DeleteObject(kb);
                    SelectObject(dc, smallF);
                    SetTextColor(dc, on ? RGB(230, 255, 255) : RGB(130, 158, 174));
                    RECT rv = on ? RECT{ vx0 + 66, vy0, vx1 - 26, vy1 } : RECT{ vx0 + 88, vy0, vx1 - 4, vy1 };
                    DrawTextW(dc, on ? Tr(L"\x0412\x041A\x041B", L"ON") : Tr(L"\x0412\x042B\x041A\x041B", L"OFF"), -1, &rv, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    SelectObject(dc, body);
                } else {
                    const float frac = it.hi > it.lo ? std::min(1.0f, std::max(0.0f, (g_settingValue[gi] - it.lo) / (it.hi - it.lo))) : 0.0f;
                    drawChamfer(vx0, vy0, vx1, vy1, 5, RGB(14, 28, 40), RGB(44, 135, 168), 1);
                    int fillW = (int)((vx1 - vx0 - 4) * frac);
                    if (fillW > 2) {
                        RECT bar = { vx0 + 2, vy0 + 2, vx0 + 2 + fillW, vy1 - 2 };
                        HBRUSH fb = CreateSolidBrush(sel ? RGB(255, 140, 32) : RGB(32, 156, 198));
                        FillRect(dc, &bar, fb); DeleteObject(fb);
                    }
                    wchar_t v[32];
                    swprintf_s(v, it.step >= 1.0f ? L"\x25C2  %.0f  \x25B8" : L"\x25C2  %.2f  \x25B8", g_settingValue[gi]);
                    SelectObject(dc, smallF);
                    SetTextColor(dc, RGB(242, 252, 255));
                    RECT rv = { vx0, vy0, vx1, vy1 };
                    DrawTextW(dc, v, -1, &rv, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    SelectObject(dc, body);
                }
                y += kMenuRowH;
            }
            if (tabN > visRows) {
                int h = visRows * kMenuRowH, top = rowTop + h * g_settingFirst / tabN, len = std::max(24, h * visRows / tabN);
                RECT sb = { W - 16, top, W - 11, top + len };
                HBRUSH hb = CreateSolidBrush(RGB(64, 200, 245));
                FillRect(dc, &sb, hb); DeleteObject(hb);
            }

            // Footer status / action note / controls hint
            SelectObject(dc, smallF);
            y = kMenuTop + kMenuRows * kMenuRowH + 8;
            RECT rs = { 24, y, W - 24, y + 24 };
            const int rsRow = g_settingHover >= 0 && g_settingHover < tabN ? g_settingHover : g_settingSel;
            const bool rsShow = rsRow >= 0 && rsRow < tabN && kSettings[idxs[rsRow]].key &&
                                !wcscmp(kSettings[idxs[rsRow]].key, L"RenderScale");
            if (g_cam.active) {
                SetTextColor(dc, RGB(255, 165, 50));
                static const wchar_t* whoC[3] = { L"\x0440\x043E\x0431\x043E\x0442\x0430", L"\x043C\x0430\x0448\x0438\x043D\x044B (\x043A\x0430\x0431\x0438\x043D\x0430)", L"\x043C\x0430\x0448\x0438\x043D\x044B (\x0441\x0437\x0430\x0434\x0438)" };
                static const wchar_t* whoEn[3] = { L"Robot camera", L"Vehicle seat", L"Vehicle chase" };
                if (g_cfg.english) swprintf_s(line, L"%ls: fwd %.0f, height %.0f  (Grip = drag, Trigger = save, B = cancel)", whoEn[g_cam.kind], *CamParams(g_cam.kind, 0), *CamParams(g_cam.kind, 1));
                else swprintf_s(line, L"\x041A\x0430\x043C\x0435\x0440\x0430 %ls: %.0f / %.0f  (\x0433\x0440\x0438\x043F \x2014 \x0442\x044F\x043D\x0443\x0442\x044C, \x043A\x0443\x0440\x043E\x043A \x2014 \x0441\x043E\x0445\x0440., B \x2014 \x043E\x0442\x043C\x0435\x043D\x0430)", whoC[g_cam.kind], *CamParams(g_cam.kind, 0), *CamParams(g_cam.kind, 1));
                DrawTextW(dc, line, -1, &rs, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
            } else if (g_settingNote) {
                SetTextColor(dc, RGB(255, 196, 90));
                DrawTextW(dc, Tr(g_settingNote, g_settingNoteEn), -1, &rs, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
            } else if (rsShow) {
                SetTextColor(dc, RGB(155, 224, 245));
                RenderSizeHint(g_settingValue[idxs[rsRow]], line, _countof(line));
                DrawTextW(dc, line, -1, &rs, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
            } else if (g_settingTab == kVRMenuNetTab && (!netSt.noteRu.empty() || !netSt.noteEn.empty())) {
                SetTextColor(dc, RGB(120, 235, 255));
                DrawTextW(dc, Tr(netSt.noteRu.c_str(), netSt.noteEn.c_str()), -1, &rs, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
            } else if (GetTickCount() - g_camOnlyVehicleAt < 3000) {
                SetTextColor(dc, RGB(255, 120, 100));
                DrawTextW(dc, Tr(L"\x041F\x043E\x043B\x043E\x0436\x0435\x043D\x0438\x0435 \x043A\x0430\x043C\x0435\x0440\x044B \x2014 \x0442\x043E\x043B\x044C\x043A\x043E \x0432 \x043C\x0430\x0448\x0438\x043D\x0435 (\x043F\x0440\x0435\x0432\x0440\x0430\x0442\x0438\x0442\x0435\x0441\x044C)",
                                 L"Camera position \x2014 vehicle form only (transform first)"), -1, &rs, DT_LEFT | DT_SINGLELINE);
                g_setup.dirty = true;
            } else if (g_tposeAt) {
                SetTextColor(dc, RGB(255, 165, 50));
                swprintf_s(line, Tr(L"\x0422-\x043F\x043E\x0437\x0430: \x0432\x0441\x0442\x0430\x043D\x044C\x0442\x0435 \x043F\x0440\x044F\x043C\x043E, \x0440\x0443\x043A\x0438 \x0432 \x0441\x0442\x043E\x0440\x043E\x043D\x044B (%d)",
                                    L"T-pose: stand straight, arms out to the sides (%d)"),
                           (int)((g_tposeAt - GetTickCount()) / 1000) + 1);
                DrawTextW(dc, line, -1, &rs, DT_LEFT | DT_SINGLELINE);
            } else if (g_tposeResult < 0) {
                SetTextColor(dc, RGB(255, 120, 100));
                DrawTextW(dc, Tr(L"\x0422-\x043F\x043E\x0437\x0430 \x043D\x0435 \x0440\x0430\x0441\x043F\x043E\x0437\x043D\x0430\x043D\x0430 \x2014 \x0440\x0443\x043A\x0438 \x0448\x0438\x0440\x0435 \x0438 \x043D\x0430 \x0443\x0440\x043E\x0432\x043D\x0435 \x043F\x043B\x0435\x0447",
                                 L"T-pose not recognised \x2014 arms wider and at shoulder height"), -1, &rs, DT_LEFT | DT_SINGLELINE);
            } else {
                SetTextColor(dc, RGB(155, 224, 245));
                float effScale = CameraEffectiveWorldScale();
                swprintf_s(line, Tr(L"\x0420\x043E\x0441\x0442: %.2f \x043C   \x00B7   \x0420\x043E\x0431\x043E\x0442: %.0f   \x00B7   \x041C\x0430\x0441\x0448\x0442\x0430\x0431: %.0f%ls",
                                    L"Height: %.2f m   \x00B7   Robot: %.0f   \x00B7   Scale: %.0f%ls"),
                           g_cfg.userEyeHeight, IKRobotEyeHeight(), effScale,
                           g_cfg.floorMatchScale ? Tr(L" (\x043F\x043E\x043B)", L" (floor)") :
                           (g_cfg.autoScale && g_cfg.userEyeHeight > 0.8f ? Tr(L" (\x0430\x0432\x0442\x043E)", L" (auto)") : L""));
                DrawTextW(dc, line, -1, &rs, DT_LEFT | DT_SINGLELINE);
            }
            SetTextColor(dc, RGB(110, 170, 195));
            RECT rh = { 24, y + 26, W - 24, y + 50 };
            DrawTextW(dc, xr.running
                      ? Tr(L"\x041B\x0443\x0447 \x043B\x044E\x0431\x043E\x0439 \x0440\x0443\x043A\x0438 + \x043A\x0443\x0440\x043E\x043A  \x00B7  \x0421\x0442\x0438\x043A\x0438: \x0432\x044B\x0431\x043E\x0440/\x0432\x043A\x043B\x0430\x0434\x043A\x0438  \x00B7  B / \x041C\x0435\x043D\x044E \x2014 \x0437\x0430\x043A\x0440\x044B\x0442\x044C",
                           L"Either hand laser + trigger  \x00B7  Sticks: select/tabs  \x00B7  B / Menu \x2014 close")
                      : Tr(L"\x041C\x044B\x0448\x044C + \x043A\x043B\x0438\x043A  \x00B7  F9 / Esc \x2014 \x0437\x0430\x043A\x0440\x044B\x0442\x044C",
                           L"Mouse + click  \x00B7  F9 / Esc \x2014 close"),
                      -1, &rh, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
            }
            if (g_pointer.valid) {
                int cx = (int)(g_pointer.u * W), cy = (int)(g_pointer.v * H);
                HBRUSH hb = CreateSolidBrush(RGB(130, 245, 255));
                HGDIOBJ ob = SelectObject(dc, hb);
                HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
                Ellipse(dc, cx - 7, cy - 7, cx + 8, cy + 8);
                HBRUSH hw = CreateSolidBrush(RGB(255, 255, 255));
                SelectObject(dc, hw);
                Ellipse(dc, cx - 3, cy - 3, cx + 4, cy + 4);
                SelectObject(dc, op); SelectObject(dc, ob);
                DeleteObject(hb); DeleteObject(hw);
            }
        } else if (g_page == 2) {
            // In-headset VR Controls Guide (exact TWFC-VR bindings, RU + EN)
            RECT rt = { 24, 13, W - 260, 48 };
            DrawTextW(dc, Tr(L"\x0423\x041F\x0420\x0410\x0412\x041B\x0415\x041D\x0418\x0415 VR  //  TWFC-VR", L"VR CONTROLS  //  TWFC-VR"),
                      -1, &rt, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

            const bool hovBack = (g_settingHoverTab == 99);
            drawChamfer(W - 252, 13, W - 130, 45, 7, hovBack ? RGB(26, 92, 128) : RGB(16, 40, 56), hovBack ? RGB(100, 235, 255) : RGB(48, 165, 210), 2);
            SelectObject(dc, tabFont);
            SetTextColor(dc, hovBack ? RGB(255, 255, 255) : RGB(165, 230, 255));
            RECT rb = { W - 252, 15, W - 130, 44 };
            DrawTextW(dc, Tr(L"\x2190 \x041D\x0410\x0417\x0410\x0414", L"\x2190 BACK"), -1, &rb, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

            drawChamfer(W - 122, 13, W - 20, 45, 7, g_settingHoverClose ? RGB(220, 62, 42) : RGB(42, 22, 26), RGB(255, 100, 72), 2);
            SetTextColor(dc, g_settingHoverClose ? RGB(255, 255, 255) : RGB(255, 165, 145));
            RECT rc = { W - 122, 15, W - 20, 44 };
            DrawTextW(dc, Tr(L"\x2715 \x0412\x042B\x0425\x041E\x0414", L"\x2715 EXIT"), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

            const bool ru = !g_cfg.english;
            const bool ga = g_cfg.gripAbilities != 0;
            struct CtrlRow { const wchar_t* key; const wchar_t* desc; bool secHdr; };
            const CtrlRow rowsRu[] = {
                { L"\x0420\x041E\x0411\x041E\x0422", L"", true },
                { L"RT / LT", L"\x041E\x0433\x043E\x043D\x044C (\x043F\x0440\x0430\x0432.)  /  \x041F\x0440\x0438\x0446\x0435\x043B (\x043B\x0435\x0432.)", false },
                { L"\x0423\x0434\x0435\x0440\x0436. B / \x0421\x0442\x0438\x043A R \x2191\x2193", ga ? L"Y: \x0441\x043C\x0435\x043D\x0430 \x043E\x0440\x0443\x0436\x0438\x044F  \x00B7  \x043D\x0430\x0440\x0443\x0436\x0443 = \x043F\x0443\x0441\x0442\x0430\x044F \x0440\x0443\x043A\x0430"
                                                               : L"\x0413\x043E\x043B\x043E-\x0434\x0443\x0433\x0430 \x043E\x0440\x0443\x0436\x0438\x044F (\x043C\x0438\x043C\x043E \x0441\x0435\x043A\x0442\x043E\x0440\x043E\x0432 = \x043F\x0443\x0441\x0442\x0430\x044F \x0440\x0443\x043A\x0430)", false },
                { ga ? L"\x0413\x0440\x0438\x043F R / \x0413\x0440\x0438\x043F L" : L"\x041A\x043B\x0438\x043A B / \x041A\x043B\x0438\x043A R3", L"\x041E\x0441\x043D\x043E\x0432\x043D\x043E\x0435 \x0443\x043C\x0435\x043D\x0438\x0435 (RB)  /  \x0412\x0442\x043E\x0440\x043E\x0435 \x0443\x043C\x0435\x043D\x0438\x0435 (LB)", false },
                { ga ? L"B / \x041B\x0435\x0432. \x0437\x0430\x043F\x044F\x0441\x0442\x044C\x0435" : L"Y / \x041B\x0435\x0432. \x0437\x0430\x043F\x044F\x0441\x0442\x044C\x0435", L"\x0413\x0440\x0430\x043D\x0430\x0442\x044B (\x043F\x0440\x0438\x0442\x044F\x043D\x0443\x0442\x044C \x0441 \x0447\x0430\x0441\x043E\x0432 \x0438\x043B\x0438 \x043A\x043D\x043E\x043F\x043A\x043E\x0439)", false },
                { L"A / X / \x0412\x0437\x043C\x0430\x0445 / L3", L"\x041F\x0440\x044B\x0436\x043E\x043A / \x041F\x0435\x0440\x0435\x0437\x0430\x0440.\x0438 \x0445\x0432\x0430\x0442 / \x0423\x0434\x0430\x0440 / \x0422\x0440\x0430\x043D\x0441\x0444\x043E\x0440\x043C\x0430\x0446\x0438\x044F", false },
                { L"\x041C\x0410\x0428\x0418\x041D\x0410 \x0418 \x0421\x0410\x041C\x041E\x041B\x0401\x0422", L"", true },
                { L"\x0412\x0437\x0433\x043B\x044F\x0434 / LT (\x0431\x0443\x0441\x0442)", L"\x041A\x0443\x0440\x0441 \x0432\x0437\x0433\x043B\x044F\x0434\x043E\x043C \x0438\x043B\x0438 \x043B\x0435\x0432\x043E\x0439 \x0440\x0443\x043A\x043E\x0439 \x043D\x0430 LT; \x043F\x0440\x0430\x0432\x0430\x044F \x0441\x0442\x0440\x0435\x043B\x044F\x0435\x0442", false },
                { L"\x0421\x0430\x043C\x043E\x043B\x0451\x0442: R-\x0441\x0442\x0438\x043A \x2191\x2193", L"\x041D\x0430\x0431\x043E\x0440 \x0438 \x0441\x0431\x0440\x043E\x0441 \x0432\x044B\x0441\x043E\x0442\x044B (A / Y)  \x00B7  L3 = \x0440\x043E\x0431\x043E\x0442", false },
                { L"\x0422\x0423\x0420\x0415\x041B\x0418", L"", true },
                { L"\x0421\x043D\x044F\x0442\x0430\x044F \x0442\x0443\x0440\x0435\x043B\x044C", L"\x041F\x0440\x044B\x0436\x043E\x043A/\x0442\x0440\x0430\x043D\x0441\x0444. \x043E\x0442\x043A\x043B. \x2014 \x0443\x0434\x0435\x0440\x0436. B (\x043E\x0440\x0443\x0436\x0438\x0435 / \x043F\x0443\x0441\x0442\x0430\x044F \x0440\x0443\x043A\x0430) \x0441\x0431\x0440\x043E\x0441\x0438\x0442", false },
            };
            const CtrlRow rowsEn[] = {
                { L"ROBOT", L"", true },
                { L"RT / LT", L"Fire (right hand)  /  Fine aim (left trigger)", false },
                { L"Hold B / R-Stick \x2191\x2193", ga ? L"Y: cycle weapons  \x00B7  release outside = empty hand"
                                                  : L"Holo weapon arc (release outside sector = empty hand)", false },
                { ga ? L"R Grip / L Grip" : L"Tap B / Click R3", L"Main ability (RB)  /  Secondary ability (LB)", false },
                { ga ? L"B / Left Wrist" : L"Y / Left Wrist", L"Grenades & mines (pull from wrist dock or press button)", false },
                { L"A / X / Swing / L3", L"Jump / Reload & grip-use / Melee punch / Transform", false },
                { L"VEHICLE & JET", L"", true },
                { L"Look / LT (boost)", L"Steer by gaze or left hand on LT; right hand aims/fires freely", false },
                { L"Jet: R-Stick \x2191\x2193", L"Ascend / Descend (A / Y)  \x00B7  L3 = transform back to robot", false },
                { L"TURRETS", L"", true },
                { L"Ripped Turret", L"Jump & transform disabled \x2014 Hold B (weapon or Empty Hand) to drop", false },
            };
            const CtrlRow* rows = ru ? rowsRu : rowsEn;
            const int nRows = (int)(sizeof(rowsRu) / sizeof(rowsRu[0]));
            int y = 62;
            for (int r = 0; r < nRows; ++r) {
                if (rows[r].secHdr) {
                    SelectObject(dc, tabFont);
                    SetTextColor(dc, RGB(255, 172, 64));
                    RECT rh = { 28, y + 4, W - 26, y + 30 };
                    DrawTextW(dc, rows[r].key, -1, &rh, DT_LEFT | DT_BOTTOM | DT_SINGLELINE);
                    SIZE ts = {};
                    GetTextExtentPoint32W(dc, rows[r].key, (int)wcslen(rows[r].key), &ts);
                    RECT rule = { 28 + ts.cx + 12, y + 20, W - 26, y + 22 };
                    HBRUSH rbr = CreateSolidBrush(RGB(150, 92, 30));
                    if (rule.right > rule.left) FillRect(dc, &rule, rbr);
                    DeleteObject(rbr);
                    y += 32;
                } else {
                    drawChamfer(20, y, W - 24, y + 35, 5, (r & 1) ? RGB(13, 25, 36) : RGB(10, 20, 30), RGB(22, 54, 74), 1);
                    SelectObject(dc, tinyF);
                    SetTextColor(dc, RGB(115, 232, 255));
                    RECT rk = { 30, y + 2, 248, y + 33 };
                    DrawTextW(dc, rows[r].key, -1, &rk, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                    SelectObject(dc, smallF);
                    SetTextColor(dc, RGB(215, 240, 250));
                    RECT rd = { 252, y + 2, W - 30, y + 33 };
                    DrawTextW(dc, rows[r].desc, -1, &rd, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                    y += 38;
                }
            }
            SelectObject(dc, smallF);
            SetTextColor(dc, RGB(110, 170, 195));
            RECT rf = { 24, H - 42, W - 24, H - 14 };
            DrawTextW(dc, Tr(L"\x041B\x0443\x0447 + [\x041D\x0430\x0437\x0430\x0434] \x0438\x043B\x0438 Y \x2014 \x043C\x0435\x043D\x044E \x043D\x0430\x0441\x0442\x0440\x043E\x0435\x043A  \x00B7  B / \x041C\x0435\x043D\x044E \x2014 \x0437\x0430\x043A\x0440\x044B\x0442\x044C",
                             L"Laser [\x2190 BACK] or Y \x2014 VR Settings  \x00B7  B / Menu \x2014 close"),
                      -1, &rf, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
            if (g_pointer.valid) {
                int cx = (int)(g_pointer.u * W), cy = (int)(g_pointer.v * H);
                HBRUSH hb = CreateSolidBrush(RGB(130, 245, 255));
                HGDIOBJ ob = SelectObject(dc, hb);
                HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
                Ellipse(dc, cx - 7, cy - 7, cx + 8, cy + 8);
                HBRUSH hw = CreateSolidBrush(RGB(255, 255, 255));
                SelectObject(dc, hw);
                Ellipse(dc, cx - 3, cy - 3, cx + 4, cy + 4);
                SelectObject(dc, op); SelectObject(dc, ob);
                DeleteObject(hb); DeleteObject(hw);
            }
        } else {
            // TWFC Weapon Setup page (page 0, gameplay only) inside the Cybertronian frame
            swprintf_s(line, L"%ls: %ls", Tr(L"\x041D\x0410\x0421\x0422\x0420\x041E\x0419\x041A\x0410 \x041E\x0420\x0423\x0416\x0418\x042F", L"WEAPON SETUP"),
                       g_ws.name.empty() ? L"-" : g_ws.name.c_str());
            CharUpperW(line);
            RECT r = { 24, 13, W - 24, 48 };
            DrawTextW(dc, line, -1, &r, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
            SelectObject(dc, body);
            SetTextColor(dc, RGB(175, 232, 250));
            const wchar_t* helpEn[] = {
                L"Right grip: hold \x2014 the gun stays put, move your hand, release",
                L"Left grip at the green cube \x2014 move the zone (foregrip, pouch)",
                L"Right grip: the orange square \x2014 where your hand is now",
                L"Gun in the left hand: the hands swap roles, each weapon keeps its own left grip",
                L"B \x2014 rotate too, A \x2014 reset the weapon, Menu \x2014 save and exit",
            };
            const wchar_t* help[] = {
                L"\x041F\x0440\x0430\x0432\x044B\x0439 \x0433\x0440\x0438\x043F: \x0434\x0435\x0440\x0436\x0438\x0442\x0435 \x2014 \x043F\x0443\x0448\x043A\x0430 \x0441\x0442\x043E\x0438\x0442, \x043F\x0435\x0440\x0435\x0434\x0432\x0438\x043D\x044C\x0442\x0435 \x0440\x0443\x043A\x0443, \x043E\x0442\x043F\x0443\x0441\x0442\x0438\x0442\x0435",
                L"\x041B\x0435\x0432\x044B\x0439 \x0433\x0440\x0438\x043F \x0443 \x0437\x0435\x043B\x0451\x043D\x043E\x0433\x043E \x043A\x0443\x0431\x0430 \x2014 \x043F\x0435\x0440\x0435\x043D\x0435\x0441\x0442\x0438 \x0437\x043E\x043D\x0443 (\x0446\x0435\x0432\x044C\x0451, \x043F\x043E\x0434\x0441\x0443\x043C\x043E\x043A)",
                L"\x041F\x0440\x0430\x0432\x044B\x0439 \x0433\x0440\x0438\x043F: \x043E\x0440\x0430\x043D\x0436\x0435\x0432\x044B\x0439 \x043A\x0432\x0430\x0434\x0440\x0430\x0442 \x2014 \x0433\x0434\x0435 \x0432\x0430\x0448\x0430 \x0440\x0443\x043A\x0430 \x0441\x0435\x0439\x0447\x0430\x0441",
                L"\x041F\x0443\x0448\x043A\x0430 \x0432 \x043B\x0435\x0432\x043E\x0439 \x0440\x0443\x043A\x0435: \x0440\x0443\x043A\x0438 \x043C\x0435\x043D\x044F\x044E\x0442\x0441\x044F \x0440\x043E\x043B\x044F\x043C\x0438, \x0445\x0432\x0430\x0442 \x043B\x0435\x0432\x043E\x0439 \x2014 \x0441\x0432\x043E\x0439 \x0434\x043B\x044F \x043A\x0430\x0436\x0434\x043E\x0433\x043E \x043E\x0440\x0443\x0436\x0438\x044F",
                L"B \x2014 \x043F\x043E\x0432\x043E\x0440\x043E\x0442 \x0442\x043E\x0436\x0435, A \x2014 \x0441\x0431\x0440\x043E\x0441 \x043E\x0440\x0443\x0436\x0438\x044F, \x041C\x0435\x043D\x044E \x2014 \x0441\x043E\x0445\x0440\x0430\x043D\x0438\x0442\x044C \x0438 \x0432\x044B\x0439\x0442\x0438",
            };
            int y = 76;
            for (const wchar_t* h : g_cfg.english ? helpEn : help) {
                RECT rr = { 26, y, W - 26, y + 32 };
                DrawTextW(dc, h, -1, &rr, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
                y += 38;
            }
            swprintf_s(line, L"%ls: %ls", Tr(L"\x041F\x043E\x0432\x043E\x0440\x043E\x0442", L"Rotation"),
                       g_setup.rotate ? Tr(L"\x0412\x041A\x041B", L"ON") : Tr(L"\x0412\x042B\x041A\x041B", L"OFF"));
            SetTextColor(dc, RGB(255, 214, 150));
            RECT rv = { 26, y + 20, W - 26, y + 54 };
            DrawTextW(dc, line, -1, &rv, DT_LEFT | DT_SINGLELINE);
            SetTextColor(dc, RGB(150, 222, 245));
            RECT ry = { 26, y + 66, W - 26, y + 98 };
            DrawTextW(dc, Tr(L"Y \x2014 \x043D\x0430\x0437\x0430\x0434 \x0432 \x043C\x0435\x043D\x044E \x043D\x0430\x0441\x0442\x0440\x043E\x0435\x043A VR", L"Y \x2014 back to VR settings menu"), -1, &ry, DT_LEFT | DT_SINGLELINE);
        }

        GdiFlush();
        const uint32_t* src = (const uint32_t*)bits;
        px.assign((size_t)W * H, 0);
        const float a = 0.93f;
        for (int yy = 0; yy < H; yy++) {
            const float scan = (yy & 2) ? 0.95f : 1.0f;
            for (int xx = 0; xx < W; xx++) {
                uint32_t v = src[yy * W + xx];
                if ((v & 0x00FFFFFF) == 0) continue;   // transparent outside chamfered octagon
                uint32_t bC = (uint32_t)((v & 0xFF) * a * scan);
                uint32_t gC = (uint32_t)(((v >> 8) & 0xFF) * a * scan);
                uint32_t rC = (uint32_t)(((v >> 16) & 0xFF) * a * scan);
                px[(size_t)yy * W + xx] = (rgba ? (rC | (gC << 8) | (bC << 16)) : (bC | (gC << 8) | (rC << 16))) | ((uint32_t)(255 * a) << 24);
            }
        }
        SelectObject(dc, oldFont); DeleteObject(title); DeleteObject(tabFont); DeleteObject(body); DeleteObject(smallF); DeleteObject(tinyF);
        SelectObject(dc, oldBmp); DeleteObject(bmp); DeleteDC(dc);
        g_setup.dirty = false;
    }
    return !px.empty();
}

static bool DrawPanel()
{
    if (!g_panelChain.sc && !CreateChain(g_panelChain, kPanelW, kPanelH)) return false;
    static std::vector<uint32_t> px;
    bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    if (!RenderPanelPixels(px, rgba)) return false;
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrAcquireSwapchainImage(g_panelChain.sc, &ai, &idx))) return false;
    xrWaitSwapchainImage(g_panelChain.sc, &wi);
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    imm->UpdateSubresource(g_panelChain.images[idx].texture, 0, nullptr, px.data(), kPanelW * 4, 0);
    imm->Release();
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(g_panelChain.sc, &ri);
    return true;
}

// The setup's marks: squares facing the head (compositor quads) - green for the zones, orange for the real right
// hand while the gun is held still (right grip).
static Chain g_markChain[2];

// Puts an S x S image (32-bit, premultiplied alpha) into every image of a still chain, each released once.
static bool FillChain(Chain& c, const std::vector<uint32_t>& px, UINT S)
{
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    for (auto& img : c.images) imm->UpdateSubresource(img.texture, 0, nullptr, px.data(), S * 4, 0);
    imm->Release();
    for (size_t k = 0; k < c.images.size(); k++) {   // (each image released once: content to show)
        uint32_t idx;
        XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
        XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
        wi.timeout = XR_INFINITE_DURATION;
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        if (XR_SUCCEEDED(xrAcquireSwapchainImage(c.sc, &ai, &idx))) { xrWaitSwapchainImage(c.sc, &wi); xrReleaseSwapchainImage(c.sc, &ri); }
    }
    return true;
}

static bool MakeSquareChain(Chain& c, float r, float g, float b)
{
    const UINT S = 32;
    if (!CreateChain(c, S, S)) return false;
    std::vector<uint32_t> px(S * S);
    bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    for (UINT y = 0; y < S; y++)
        for (UINT x = 0; x < S; x++) {
            bool edge = x < 3 || y < 3 || x >= S - 3 || y >= S - 3;
            float a = edge ? 0.95f : 0.45f;   // premultiplied
            uint32_t R = (uint32_t)(255 * r * a), G = (uint32_t)(255 * g * a), B = (uint32_t)(255 * b * a);
            px[y * S + x] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | ((uint32_t)(255 * a) << 24);
        }
    return FillChain(c, px, S);
}

// A bar from a to b (LOCAL) width wide: a strip of c's image turned about its length to face the eyes (head).
static bool BarQuad(const XrPosef& head, XrVector3f a, XrVector3f b, float width, const Chain& c, const XrRect2Di& rect,
                    XrCompositionLayerQuad& q)
{
    XrVector3f d = { b.x - a.x, b.y - a.y, b.z - a.z };
    float len = sqrtf(d.x * d.x + d.y * d.y + d.z * d.z);
    if (len < 0.02f) return false;
    XrVector3f up = { d.x / len, d.y / len, d.z / len }, mid = { (a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f, (a.z + b.z) * 0.5f };
    XrVector3f v = { head.position.x - mid.x, head.position.y - mid.y, head.position.z - mid.z };
    float k = v.x * up.x + v.y * up.y + v.z * up.z;
    XrVector3f back = { v.x - up.x * k, v.y - up.y * k, v.z - up.z * k };
    float bl = sqrtf(back.x * back.x + back.y * back.y + back.z * back.z);
    if (bl < 1e-4f) return false;
    back = { back.x / bl, back.y / bl, back.z / bl };
    XrVector3f right = { up.y * back.z - up.z * back.y, up.z * back.x - up.x * back.z, up.x * back.y - up.y * back.x };   // up x back
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = c.sc;
    q.subImage.imageRect = rect;
    q.pose.orientation = BasisToQuat(right, up, back);
    q.pose.position = mid;
    q.size = { width, len };
    return true;
}

// Glowing cyan laser beam texture (16x128, soft transverse falloff + bright core)
static Chain g_laserBeamChain, g_laserDotChain, g_laserDotActiveChain, g_menuVrBtnChain;

static bool MakeLineChain(Chain& c, float r, float g, float b)
{
    const UINT W = 16, H = 128;
    if (!CreateChain(c, W, H)) return false;
    std::vector<uint32_t> px(W * H);
    bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    for (UINT y = 0; y < H; y++) {
        float v = (y + 0.5f) / H;
        float endFade = std::min(1.0f, std::min(v / 0.08f, (1.0f - v) / 0.08f));
        for (UINT x = 0; x < W; x++) {
            float u = fabsf((x + 0.5f) / W * 2.0f - 1.0f);
            float core = std::max(0.0f, 1.0f - u * u);
            float a = core * core * 0.92f * endFade;
            float hi = core * core * core * 0.65f;
            float cr = std::min(1.0f, r + (1.0f - r) * hi);
            float cg = std::min(1.0f, g + (1.0f - g) * hi);
            float cb = std::min(1.0f, b + (1.0f - b) * hi);
            uint32_t R = (uint32_t)(255 * cr * a), G = (uint32_t)(255 * cg * a), B = (uint32_t)(255 * cb * a);
            px[y * W + x] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | ((uint32_t)(255 * a) << 24);
        }
    }
    return FillChain(c, px, W);
}

static bool UploadRectChain(Chain& c, UINT w, UINT h, const std::vector<uint32_t>& px)
{
    if ((!c.sc || c.width != w || c.height != h) && !CreateChain(c, w, h)) return false;
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrAcquireSwapchainImage(c.sc, &ai, &idx))) return false;
    xrWaitSwapchainImage(c.sc, &wi);
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    imm->UpdateSubresource(c.images[idx].texture, 0, nullptr, px.data(), w * 4, 0);
    imm->Release();
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(c.sc, &ri);
    return true;
}

// The menu's ray: a glowing cyan beam from the active laser hand to the point on the VR settings / controls panel.
static bool BuildRay(const XrPosef& head, XrCompositionLayerQuad& q)
{
    if (!g_setup.active || (g_page != 1 && g_page != 2) || !g_pointer.valid) return false;
    if (!g_laserBeamChain.sc && !MakeLineChain(g_laserBeamChain, 0.22f, 0.86f, 1.0f)) return false;
    return BarQuad(head, g_pointer.from, g_pointer.to, 0.009f, g_laserBeamChain, { { 0, 0 }, { 16, 128 } }, q);
}

// Shared ray-quad intersection for theater menu screen, docked VR SETTINGS button, and VR settings panel.
static bool IntersectQuad(const XrCompositionLayerQuad& quad, const XrPosef& aim,
                          float& outU, float& outV, XrVector3f& outHit, float& outDist)
{
    XrVector3f dir = Rotate(aim.orientation, { 0, 0, -1 });
    XrQuaternionf inv = QuatConj(quad.pose.orientation);
    const auto& p = quad.pose.position;
    XrVector3f o = Rotate(inv, { aim.position.x - p.x, aim.position.y - p.y, aim.position.z - p.z });
    XrVector3f d = Rotate(inv, dir);
    if (o.z >= 0.0f && d.z < -0.001f) {
        float t = -o.z / d.z;
        if (t < 0.03f || t > 8.0f) return false;
        float x = o.x + t * d.x, y = o.y + t * d.y;
        float u = 0.5f + x / quad.size.width, v = 0.5f - y / quad.size.height;
        if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return false;
        outU = u; outV = v; outDist = t;
        XrVector3f localHit = Rotate(quad.pose.orientation, { x, y, 0.005f });
        outHit = { p.x + localHit.x, p.y + localHit.y, p.z + localHit.z };
        return true;
    }
    return false;
}

// Stage 1.4: Docked "НАСТРОЙКИ VR" / "VR SETTINGS" button below the game's theater menu screen (works without keyboard / PSVR2).
static int BuildMenuVRButton(const XrPosef& head, const XrCompositionLayerQuad& screen, XrTime time, XrCompositionLayerQuad (&out)[2])
{
    if (g_setup.active || GameMoviePlaying() || !time) { g_menuVrBtnHover = false; return 0; }
    static int s_lastHover = -1, s_lastLang = -1;
    static bool s_trigWas = false, s_aWas = false;

    const UINT W = 680, H = 96;
    const float bw = std::max(0.84f, screen.size.width * 0.34f);
    const float bh = bw * ((float)H / (float)W);
    XrVector3f mUp  = Rotate(screen.pose.orientation, { 0, 1, 0 });
    XrVector3f mNrm = Rotate(screen.pose.orientation, { 0, 0, 1 });
    // Square VR backbuffers letterbox 16:9 menus vertically; dock the dual-pill bar right below the 16:9 menu frame.
    const float visH = std::min(screen.size.height, screen.size.width * (9.0f / 16.0f));
    float drop = visH * 0.5f + bh * 0.65f + 0.06f;
    XrQuaternionf tiltUp = { sinf(0.08f), 0, 0, cosf(0.08f) };

    XrCompositionLayerQuad btn = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    btn.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    btn.space = xr.localSpace;
    btn.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    btn.pose.position = {
        screen.pose.position.x - mUp.x * drop + mNrm.x * 0.08f,
        screen.pose.position.y - mUp.y * drop + mNrm.y * 0.08f,
        screen.pose.position.z - mUp.z * drop + mNrm.z * 0.08f
    };
    btn.pose.orientation = QuatMul(screen.pose.orientation, tiltUp);
    btn.size = { bw, bh };

    int hitHand = g_menuHand.load();
    XrPosef aim = {};
    XrVector3f hitPos = {};
    float u = 0, v = 0, dist = 0;
    bool hoveredAny = xr.aimSpace[hitHand] && LocateHand(xr.aimSpace[hitHand], time, aim) && IntersectQuad(btn, aim, u, v, hitPos, dist);
    if (!hoveredAny) {
        int alt = hitHand ^ 1;
        XrPosef altAim = {};
        if (xr.aimSpace[alt] && LocateHand(xr.aimSpace[alt], time, altAim) && IntersectQuad(btn, altAim, u, v, hitPos, dist)) {
            hitHand = alt;
            g_menuHand = alt;
            aim = altAim;
            hoveredAny = true;
        }
    }
    int hovWhich = 0;   // 1 = VR SETTINGS, 3 = CONTROLS
    if (hoveredAny) {
        if (u < 0.490f) hovWhich = 1;
        else if (u > 0.510f) hovWhich = 3;
    }
    g_menuVrBtnHover = (hovWhich != 0);
    if (hovWhich && s_lastHover != hovWhich) VRHaptic(hitHand, 0.25f, 0.025f);

    bool trig = GetFloat(xr.trigger[hitHand]) > 0.65f;
    bool aBtn = GetBool(xr.btn[kA]);
    if (hovWhich && ((trig && !s_trigWas) || (aBtn && !s_aWas))) {
        g_menuVrBtnClick = hovWhich;
        Log("vr: game menu button -> opening %s",
            hovWhich == 3 ? "VR controls guide" : "VR settings");
    }
    s_trigWas = trig;
    s_aWas = aBtn;

    if (!g_menuVrBtnChain.sc || s_lastHover != hovWhich || s_lastLang != g_cfg.english) {
        s_lastHover = hovWhich;
        s_lastLang = g_cfg.english;
        BITMAPINFO bi = {};
        bi.bmiHeader = { sizeof(BITMAPINFOHEADER), (LONG)W, -(LONG)H, 1, 32, BI_RGB };
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp) { DeleteDC(dc); return 0; }
        HGDIOBJ ob = SelectObject(dc, bmp);
        memset(bits, 0, (size_t)W * H * 4);
        auto drawPill = [&](int x0, int x1, bool hov, COLORREF brdIdle, const wchar_t* label) {
            const int c = 14;
            POINT pts[8] = { { x0 + c, 4 }, { x1 - c, 4 }, { x1, 4 + c }, { x1, (LONG)H - 4 - c },
                             { x1 - c, (LONG)H - 4 }, { x0 + c, (LONG)H - 4 }, { x0, (LONG)H - 4 - c }, { x0, 4 + c } };
            HBRUSH br = CreateSolidBrush(hov ? RGB(24, 92, 122) : RGB(10, 24, 36));
            HPEN pn = CreatePen(PS_SOLID, hov ? 4 : 3, hov ? RGB(255, 175, 58) : brdIdle);
            HGDIOBJ ob2 = SelectObject(dc, br), op2 = SelectObject(dc, pn);
            Polygon(dc, pts, 8);
            SelectObject(dc, op2); SelectObject(dc, ob2);
            DeleteObject(br); DeleteObject(pn);
            SetTextColor(dc, hov ? RGB(255, 248, 220) : RGB(205, 244, 255));
            RECT rc = { x0 + 10, 4, x1 - 10, (LONG)H - 4 };
            DrawTextW(dc, label, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        };
        HFONT fn = CreateFontW(-32, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        HGDIOBJ of = SelectObject(dc, fn);
        SetBkMode(dc, TRANSPARENT);
        drawPill(4, (int)W / 2 - 8, hovWhich == 1, RGB(48, 205, 250), Tr(L"\x041D\x0410\x0421\x0422\x0420\x041E\x0419\x041A\x0418 VR", L"VR SETTINGS"));
        drawPill((int)W / 2 + 8, (int)W - 4, hovWhich == 3, RGB(255, 175, 58), Tr(L"\x0423\x041F\x0420\x0410\x0412\x041B\x0415\x041D\x0418\x0415", L"CONTROLS"));
        GdiFlush();
        std::vector<uint32_t> px((size_t)W * H, 0);
        const uint32_t* src = (const uint32_t*)bits;
        const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        for (UINT y = 0; y < H; y++) {
            float scan = (y & 2) ? 0.94f : 1.0f;
            for (UINT x = 0; x < W; x++) {
                uint32_t col = src[y * W + x];
                if ((col & 0x00FFFFFF) == 0) continue;
                float a = hovWhich ? 0.96f : 0.90f;
                uint32_t r = (uint32_t)(((col >> 16) & 0xFF) * a * scan);
                uint32_t g = (uint32_t)(((col >> 8) & 0xFF) * a * scan);
                uint32_t b = (uint32_t)((col & 0xFF) * a * scan);
                px[y * W + x] = (rgba ? (r | (g << 8) | (b << 16)) : (b | (g << 8) | (r << 16))) | ((uint32_t)(255 * a) << 24);
            }
        }
        SelectObject(dc, of); DeleteObject(fn);
        SelectObject(dc, ob); DeleteObject(bmp); DeleteDC(dc);
        if (!UploadRectChain(g_menuVrBtnChain, W, H, px)) return 0;
    }
    btn.subImage.swapchain = g_menuVrBtnChain.sc;
    btn.subImage.imageRect = { { 0, 0 }, { (int32_t)W, (int32_t)H } };
    out[0] = btn;
    if (hovWhich && (g_laserBeamChain.sc || MakeLineChain(g_laserBeamChain, 0.22f, 0.86f, 1.0f))) {
        if (BarQuad(head, aim.position, hitPos, 0.009f, g_laserBeamChain, { { 0, 0 }, { 16, 128 } }, out[1]))
            return 2;
    }
    return 1;
}

// Stage 1.2 + 1.3: Unified VR laser + hit dot onto the game's Scaleform menu screen (dual-hand auto-switch + haptics).
static bool IntersectTheaterScreen(const XrCompositionLayerQuad& screen, const XrPosef& aim,
                                   float& outU, float& outV, XrVector3f& outHit,
                                   XrQuaternionf& outHitOri, float& outDist)
{
    float angRad = g_cfg.menuCurveDeg * 0.0174532925f;
    if (xr.hasCylinder && g_cfg.menuCurved && angRad > 0.05f && screen.size.width > 0.1f && screen.size.height > 0.1f) {
        float centralAngle = std::min(std::max(angRad, 0.10f), 1.57f);
        float radius = screen.size.width / centralAngle;
        XrVector3f back = Rotate(screen.pose.orientation, { 0.0f, 0.0f, 1.0f });
        XrVector3f axisPos = {
            screen.pose.position.x + back.x * radius,
            screen.pose.position.y + back.y * radius,
            screen.pose.position.z + back.z * radius
        };
        XrQuaternionf inv = QuatConj(screen.pose.orientation);
        XrVector3f o = Rotate(inv, { aim.position.x - axisPos.x, aim.position.y - axisPos.y, aim.position.z - axisPos.z });
        XrVector3f d = Rotate(inv, Rotate(aim.orientation, { 0.0f, 0.0f, -1.0f }));
        float A = d.x * d.x + d.z * d.z;
        if (A < 1e-5f) return false;
        float B = o.x * d.x + o.z * d.z;
        float C = o.x * o.x + o.z * o.z - radius * radius;
        if (C >= 0.0f && B >= 0.0f) return false;
        float disc = B * B - A * C;
        if (disc < 0.0f) return false;
        float t = (-B + sqrtf(disc)) / A;
        if (t < 0.03f || t > 8.0f) return false;
        float hx = o.x + t * d.x, hy = o.y + t * d.y, hz = o.z + t * d.z;
        float theta = atan2f(hx, -hz);
        float u = 0.5f + theta / centralAngle;
        float v = 0.5f - hy / screen.size.height;
        if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return false;
        float sn = sinf(theta), cs = cosf(theta);
        XrVector3f off = Rotate(screen.pose.orientation, { hx - sn * 0.005f, hy, hz + cs * 0.005f });
        outU = u; outV = v; outDist = t;
        outHit = { axisPos.x + off.x, axisPos.y + off.y, axisPos.z + off.z };
        outHitOri = QuatMul(screen.pose.orientation, { 0.0f, sinf(-theta * 0.5f), 0.0f, cosf(-theta * 0.5f) });
        return true;
    }
    outHitOri = screen.pose.orientation;
    return IntersectQuad(screen, aim, outU, outV, outHit, outDist);
}

static bool MakeDotChain(Chain& c, float r, float g, float b);
static int BuildMenuPointerLayers(const XrPosef& head, const XrCompositionLayerQuad& screen, XrTime time,
                                  bool suppressed, XrCompositionLayerQuad (&out)[2])
{
    static bool s_armed[2] = {};
    static bool s_prevHover = false;
    if (!time || suppressed || GameMoviePlaying()) {
        s_armed[0] = s_armed[1] = false;
        s_prevHover = false;
        g_menuRayOnPanel = false;
        GfxMenuPointer(-1.0f, -1.0f, false, 0.0f, false);
        return 0;
    }
    int h = g_menuHand.load();
    XrPosef aim = {};
    XrVector3f hitPos = {};
    XrQuaternionf hitOri = screen.pose.orientation;
    float u = 0, v = 0, dist = 0;
    bool haveAim = xr.aimSpace[h] && LocateHand(xr.aimSpace[h], time, aim);
    bool hit = haveAim && IntersectTheaterScreen(screen, aim, u, v, hitPos, hitOri, dist);
    if (!hit) {
        int alt = h ^ 1;
        XrPosef altAim = {}; XrVector3f altHit = {}; XrQuaternionf altOri = screen.pose.orientation;
        float altU = 0, altV = 0, altDist = 0;
        if (xr.aimSpace[alt] && LocateHand(xr.aimSpace[alt], time, altAim) &&
            IntersectTheaterScreen(screen, altAim, altU, altV, altHit, altOri, altDist)) {
            h = alt;
            g_menuHand = alt;
            aim = altAim; hitPos = altHit; hitOri = altOri; u = altU; v = altV; dist = altDist;
            haveAim = true;
            hit = true;
        }
    }
    if (!haveAim) {
        g_menuRayOnPanel = false;
        GfxMenuPointer(-1.0f, -1.0f, false, 0.0f, true);
        return 0;
    }
    if (!g_laserBeamChain.sc && !MakeLineChain(g_laserBeamChain, 0.22f, 0.86f, 1.0f)) return 0;
    if (!g_laserDotChain.sc && !MakeDotChain(g_laserDotChain, 0.25f, 0.88f, 1.0f)) return 0;
    if (!g_laserDotActiveChain.sc && !MakeDotChain(g_laserDotActiveChain, 1.0f, 0.72f, 0.20f)) return 0;

    bool down = GetFloat(xr.trigger[h]) > 0.55f;
    if (hit) {
        if (!down) s_armed[h] = true;
        g_menuRayOnPanel = true;
        float wheel = g_menuWheelAcc.exchange(0.0f);
        bool hov = false;
        if (ServerBrowserIsOpen()) {
            GfxMenuPointer(-1.0f, -1.0f, false, 0.0f, false);
            ServerBrowserPointer(u, v, s_armed[h] && down, wheel, true, false);
            hov = ServerBrowserPointerHover();
        } else {
            GfxMenuPointer(u, v, s_armed[h] && down, wheel, true);
            hov = GfxMenuPointerHover();
        }
        if (hov && !s_prevHover) VRHaptic(h, 0.16f, 0.014f);
        s_prevHover = hov;
    } else {
        s_armed[h] = false;
        s_prevHover = false;
        g_menuRayOnPanel = false;
        if (ServerBrowserIsOpen()) ServerBrowserPointer(-1.0f, -1.0f, false, 0.0f, false, false);
        GfxMenuPointer(-1.0f, -1.0f, false, 0.0f, true);
    }

    XrVector3f dir = Rotate(aim.orientation, { 0, 0, -1 });
    XrVector3f rayEnd = hit ? hitPos : XrVector3f{ aim.position.x + dir.x * 0.22f, aim.position.y + dir.y * 0.22f, aim.position.z + dir.z * 0.22f };
    int nLayers = 0;
    if (BarQuad(head, aim.position, rayEnd, 0.008f, g_laserBeamChain, { { 0, 0 }, { 16, 128 } }, out[nLayers]))
        nLayers++;
    if (hit) {
        const float dotSize = (s_armed[h] && down) ? 0.036f : 0.028f;
        XrCompositionLayerQuad& d = out[nLayers++];
        d = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        d.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        d.space = xr.localSpace;
        d.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        d.subImage.swapchain = (s_armed[h] && down) ? g_laserDotActiveChain.sc : g_laserDotChain.sc;
        d.subImage.imageRect = { { 0, 0 }, { 64, 64 } };
        d.pose.position = hitPos;
        d.pose.orientation = hitOri;
        d.size = { dotSize, dotSize };
    }
    return nLayers;
}

// A mounted turret's handrails (UpdateTurretGrips): the two grips and the bar under them, turned with the gun as the
// eyes are. Drawn like the game's machinery (before: plain grey rods, green while held): dark gunmetal shaded round,
// steel collars at the ends, finger grooves on the grips, panel seams on the bar, and a lamp strip and rings on the
// grips that tell them - dim blue, bright blue with a free hand at one, the game's orange while held.
static Chain g_gripChain[4];   // the grips as looked (idle, a hand at it, held), the bar
static const UINT kGripTexW = 32, kGripTexH = 128;

static bool MakeGripChain(Chain& c, int look)   // look 3 = the bar
{
    const UINT W = kGripTexW, H = kGripTexH;
    if (!CreateChain(c, W, H)) return false;
    std::vector<uint32_t> px(W * H);
    bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    static const float kLamp[4][3] = { { 0.12f, 0.42f, 0.75f }, { 0.5f, 0.92f, 1.0f }, { 1.0f, 0.58f, 0.2f }, { 0.1f, 0.35f, 0.6f } };
    const float* lamp = kLamp[look];
    bool bar = look == 3;
    float lit = look == 1 ? 1.2f : 1.0f;   // (a hand at it: the metal lit up a little too)
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };
    for (UINT y = 0; y < H; y++)
        for (UINT x = 0; x < W; x++) {
            // u across (-1..1), v along (0..1); its silhouette (half width hw), the metal and the lamp light by v
            float u = (x + 0.5f) / W * 2.0f - 1.0f, v = (y + 0.5f) / H;
            float end = fminf(v, 1.0f - v);
            float hw, metal[3] = { 0.26f, 0.28f, 0.32f }, glow = 0.0f, shade = 1.0f;
            if (end < 0.09f) {                      // a steel collar, its end chamfered
                hw = 0.8f + 0.2f * clamp01(end / 0.025f);
                metal[0] = 0.5f; metal[1] = 0.52f; metal[2] = 0.56f;
                if (fabsf(end - 0.05f) < 0.008f) shade = 0.55f;   // (a groove round it)
            } else if (end < 0.12f) {               // a dark seam with a lamp ring (the bar: a plain seam)
                hw = 0.86f;
                metal[0] = metal[1] = metal[2] = 0.07f;
                glow = bar ? 0.0f : 0.9f;
            } else if (!bar) {                      // the grip: four finger grooves between ridges
                float ph = (v - 0.12f) / 0.76f * 4.0f, ridge = powf(fabsf(cosf(3.14159265f * ph)), 6.0f);
                hw = 0.72f + 0.1f * ridge;
                shade = 0.78f + 0.22f * ridge;
            } else {                                // the bar: panels with seams and a rivet at each
                float ph = (v - 0.12f) / 0.76f * 5.0f, f = ph - floorf(ph);
                hw = 0.8f;
                if (f < 0.04f || f > 0.96f) shade = 0.4f;
                float rv = (fminf(f, 1.0f - f) - 0.12f) * 12.0f, rr = rv * rv + (u + 0.45f) * (u + 0.45f) * 40.0f;
                if (rr < 1.0f) shade = 1.3f;
            }
            float a = clamp01((hw - fabsf(u)) * W * 0.5f);   // (soft edge, about a pixel)
            float un = u / hw, n = sqrtf(fmaxf(0.0f, 1.0f - un * un));
            // round, lit from the upper left: diffuse and a highlight; a dark rim
            float diff = clamp01(0.25f + 0.75f * (0.8f * n - 0.35f * un)), spec = 0.5f * expf(-(un + 0.4f) * (un + 0.4f) / 0.02f);
            if (fabsf(u) > hw - 4.0f / W) shade *= 0.55f;
            float col[3];
            for (int k = 0; k < 3; k++) col[k] = (metal[k] * diff * lit + spec * 0.9f) * shade + lamp[k] * glow * (0.6f + 0.4f * n);
            // the lamp strip down the grip's side (dimmer in the grooves), a thin one along the bar's middle
            float sw = bar ? 0.08f : 0.1f, sc = bar ? 0.0f : 0.35f;
            if (end >= 0.12f && fabsf(un - sc) < sw) {
                float s = clamp01((sw - fabsf(un - sc)) * W * 0.5f) * (bar ? 0.6f : 0.55f + 0.45f * shade);
                for (int k = 0; k < 3; k++) col[k] = col[k] * (1.0f - s) + lamp[k] * s;
            }
            uint32_t R = (uint32_t)(255 * clamp01(col[0]) * a), G = (uint32_t)(255 * clamp01(col[1]) * a), B = (uint32_t)(255 * clamp01(col[2]) * a);
            px[y * W + x] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | ((uint32_t)(255 * a) << 24);
        }
    return FillChain(c, px, W);
}

// q[0], q[1] = the grips, q[2] = the bar under them; false when not on a turret
static bool BuildTurretGrips(const XrPosef& head, XrCompositionLayerQuad q[3])
{
    if (!g_tg.on || g_setup.active) return false;
    for (int i = 0; i < 4; i++)
        if (!g_gripChain[i].sc && !MakeGripChain(g_gripChain[i], i)) { g_tg.on = false; return false; }
    const XrRect2Di all = { { 0, 0 }, { (int32_t)kGripTexW, (int32_t)kGripTexH } };
    bool ok = true;
    XrVector3f low[2];
    for (int g = 0; g < 2; g++) {
        XrVector3f c, u;
        TurretGripAt(g, c, u);
        int look = g_tg.held[0] == g || g_tg.held[1] == g ? 2 : g_tg.hover == g ? 1 : 0;
        low[g] = { c.x - u.x * kTurretGripHalf, c.y - u.y * kTurretGripHalf, c.z - u.z * kTurretGripHalf };
        ok &= BarQuad(head, low[g], { c.x + u.x * kTurretGripHalf, c.y + u.y * kTurretGripHalf, c.z + u.z * kTurretGripHalf },
                      0.045f, g_gripChain[look], all, q[g]);
    }
    ok &= BarQuad(head, low[0], low[1], 0.034f, g_gripChain[3], all, q[2]);
    return ok;
}

// i: 0 = the gun's front zone, 1 = the pouch, 2 = the real right hand (the weapon page only)
static bool BuildZoneMark(int i, XrTime t, const XrPosef& head, XrCompositionLayerQuad& q)
{
    if (!g_setup.active || g_page != 0) return false;
    XrVector3f at;
    if (i < 2) at = g_setup.cube[i];
    else {
        XrPosef gp;
        if (!g_calib.active || !LocateHand(xr.gripSpace[GunIdx()], t, gp)) return false;
        at = gp.position;
    }
    Chain& c = g_markChain[i == 2];
    if (!c.sc && !(i == 2 ? MakeSquareChain(c, 1.0f, 0.58f, 0.2f) : MakeSquareChain(c, 0.16f, 1.0f, 0.31f))) return false;
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = c.sc;
    q.subImage.imageRect = { { 0, 0 }, { 32, 32 } };
    q.pose.orientation = head.orientation;
    q.pose.position = at;
    float s = i == 2 ? 0.05f : g_setup.grab == i ? 0.1f : 0.08f;
    q.size = { s, s };
    return true;
}

// The pickup a squeeze of the pointing hand's grip would pull (pull.cpp, placed by camera.cpp): a small pulsing blue
// dot at its middle, over the scene (as Boneworks marks it; a ring round the whole item was too loud). Before, only a
// tick in the controller told it, and the hand often grabbed at air.
static std::mutex g_pullMarkMutex;
static struct { bool on; XrVector3f at; float radius; DWORD tick; } g_pullMark;
static Chain g_pullRing;

void VRSetPullMark(bool on, const float local[3], float radiusM)
{
    std::lock_guard<std::mutex> lock(g_pullMarkMutex);
    g_pullMark.on = on;
    if (on) { g_pullMark.at = { local[0], local[1], local[2] }; g_pullMark.radius = radiusM; g_pullMark.tick = GetTickCount(); }
}

static bool MakeDotChain(Chain& c, float r, float g, float b)
{
    const UINT S = 64;
    if (!CreateChain(c, S, S)) return false;
    std::vector<uint32_t> px(S * S);
    bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };
    for (UINT y = 0; y < S; y++)
        for (UINT x = 0; x < S; x++) {
            float dx = x + 0.5f - S / 2.0f, dy = y + 0.5f - S / 2.0f, d = sqrtf(dx * dx + dy * dy);
            // a coloured disc (radius 20 of 32), lighter in the middle, in a thin dark outline (to 25), soft edges;
            // premultiplied alpha
            float core = clamp01(20.5f - d), edge = clamp01(25.5f - d);
            float hi = 0.45f * clamp01((9.0f - d) / 6.0f);
            float a = core * 0.95f + (edge - core) * 0.55f;
            float cr = (r + (1.0f - r) * hi) * core, cg = (g + (1.0f - g) * hi) * core, cb = (b + (1.0f - b) * hi) * core;
            uint32_t R = (uint32_t)(255 * cr * 0.95f), G = (uint32_t)(255 * cg * 0.95f), B = (uint32_t)(255 * cb * 0.95f);
            px[y * S + x] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | ((uint32_t)(255 * a) << 24);
        }
    return FillChain(c, px, S);
}

static bool BuildPullMark(const XrPosef& head, XrCompositionLayerQuad& q)
{
    XrVector3f at;
    {
        std::lock_guard<std::mutex> lock(g_pullMarkMutex);
        if (!g_pullMark.on || GetTickCount() - g_pullMark.tick > 300) return false;
        at = g_pullMark.at;
    }
    if (!g_cfg.pullMark || g_setup.active) return false;
    if (!g_pullRing.sc && !MakeDotChain(g_pullRing, 0.3f, 0.8f, 1.0f)) { g_cfg.pullMark = 0; return false; }
    float dx = at.x - head.position.x, dy = at.y - head.position.y, dz = at.z - head.position.z;
    float dist = sqrtf(dx * dx + dy * dy + dz * dz);
    if (dist < 0.05f) return false;
    // at the middle of the drawn item (its bounds), the same small size in view whatever the item (the dot ~1 degree,
    // not under ~1 cm close up), gently pulsing
    float size = std::max(dist * 0.028f, 0.014f) * (1.0f + 0.12f * sinf(GetTickCount() * 0.0094f));
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_pullRing.sc;
    q.subImage.imageRect = { { 0, 0 }, { 64, 64 } };
    q.pose.orientation = head.orientation;
    q.pose.position = at;
    q.size = { size, size };
    return true;
}

static bool BuildPanel(XrCompositionLayerQuad& q)
{
    if (!g_setup.active || !DrawPanel()) return false;
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_panelChain.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)kPanelW, (int32_t)kPanelH } };
    q.pose = g_setup.panel;
    q.size = { kPanelW / 1000.0f, kPanelH / 1000.0f };
    return true;
}

// Green cubes for the zones, drawn into each eye's image (projected on the CPU, one coloured triangle list).
static const char* kCubeHLSL = R"(
void VS(float4 p : POSITION, float4 c : COLOR, out float4 op : SV_Position, out float4 oc : COLOR) { op = p; oc = c; }
float4 PS(float4 p : SV_Position, float4 c : COLOR) : SV_Target { return c; }
)";

static struct CubeDrawer {
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11InputLayout* layout = nullptr;
    ID3D11Buffer* vb = nullptr;
    ID3D11BlendState* blend = nullptr;
    ID3D11RasterizerState* raster = nullptr;
    bool tried = false;

    bool Init(ID3D11Device* dev)
    {
        if (tried) return vs != nullptr;
        tried = true;
        HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = dc ? (pD3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
        ID3DBlob *vsb = nullptr, *psb = nullptr;
        if (!compile || FAILED(compile(kCubeHLSL, strlen(kCubeHLSL), "cube", nullptr, nullptr, "VS", "vs_4_0", 0, 0, &vsb, nullptr)) ||
            FAILED(compile(kCubeHLSL, strlen(kCubeHLSL), "cube", nullptr, nullptr, "PS", "ps_4_0", 0, 0, &psb, nullptr))) {
            SafeRelease(vsb);
            Log("vr: cube shader failed");
            return false;
        }
        dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
        dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
        D3D11_INPUT_ELEMENT_DESC el[] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                                          { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
        dev->CreateInputLayout(el, 2, vsb->GetBufferPointer(), vsb->GetBufferSize(), &layout);
        vsb->Release(); psb->Release();
        D3D11_BUFFER_DESC bd = { 32 * 36 * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0 };
        dev->CreateBuffer(&bd, nullptr, &vb);
        D3D11_BLEND_DESC bl = {};
        bl.RenderTarget[0] = { TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_ZERO, D3D11_BLEND_ONE,
                               D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL };
        dev->CreateBlendState(&bl, &blend);
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = FALSE;
        dev->CreateRasterizerState(&rd, &raster);
        return vs && ps && layout && vb && blend && raster;
    }
} g_cubes;

// called by CopyToChain for an eye image while the setup is on
static void DrawSetupCubes(ID3D11DeviceContext* imm, ID3D11RenderTargetView* rtv, UINT w, UINT h, const XrPosef& eye, const XrFovf& fov)
{
    if (!g_setup.active || !g_cubes.Init(xr.device)) return;
    struct V { float p[4], c[4]; };
    static V verts[4 * 36];
    int n = 0;
    float tl = tanf(fov.angleLeft), tr = tanf(fov.angleRight), tu = tanf(fov.angleUp), td = tanf(fov.angleDown);
    XrQuaternionf inv = QuatConj(eye.orientation);
    static const int faces[6][4] = { { 0, 1, 3, 2 }, { 4, 6, 7, 5 }, { 0, 4, 5, 1 }, { 2, 3, 7, 6 }, { 0, 2, 6, 4 }, { 1, 5, 7, 3 } };
    for (int i = 0; i < 2; i++) {
        float hs = (g_setup.grab == i ? 0.05f : 0.04f);
        float col[4] = { 0.15f, 1.0f, 0.3f, g_setup.grab == i ? 0.65f : 0.4f };
        float clip[8][4];
        bool ok = true;
        for (int k = 0; k < 8 && ok; k++) {
            XrVector3f c = g_setup.cube[i];
            XrVector3f v = { c.x + (k & 1 ? hs : -hs), c.y + (k & 2 ? hs : -hs), c.z + (k & 4 ? hs : -hs) };
            XrVector3f e = Rotate(inv, { v.x - eye.position.x, v.y - eye.position.y, v.z - eye.position.z });
            if (e.z > -0.02f) { ok = false; break; }   // behind the eye
            float x = e.x / -e.z, y = e.y / -e.z, z = -e.z;
            clip[k][0] = (2 * x - (tr + tl)) / (tr - tl) * z;
            clip[k][1] = (2 * y - (tu + td)) / (tu - td) * z;
            clip[k][2] = 0.5f * z;
            clip[k][3] = z;
        }
        if (!ok) continue;
        for (auto& f : faces) {
            const int tri[6] = { f[0], f[1], f[2], f[0], f[2], f[3] };
            for (int k : tri) { memcpy(verts[n].p, clip[k], sizeof(clip[k])); memcpy(verts[n].c, col, sizeof(col)); n++; }
        }
    }
    if (!n) return;
    ID3D11DeviceContext* dc = nullptr;
    if (FAILED(xr.device->CreateDeferredContext(0, &dc))) return;
    dc->UpdateSubresource(g_cubes.vb, 0, nullptr, verts, 0, 0);
    D3D11_VIEWPORT vp = { 0, 0, (float)w, (float)h, 0, 1 };
    dc->RSSetViewports(1, &vp);
    dc->RSSetState(g_cubes.raster);
    dc->OMSetRenderTargets(1, &rtv, nullptr);
    dc->OMSetBlendState(g_cubes.blend, nullptr, 0xFFFFFFFF);
    UINT stride = sizeof(V), offset = 0;
    dc->IASetInputLayout(g_cubes.layout);
    dc->IASetVertexBuffers(0, 1, &g_cubes.vb, &stride, &offset);
    dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    dc->VSSetShader(g_cubes.vs, nullptr, 0);
    dc->PSSetShader(g_cubes.ps, nullptr, 0);
    dc->Draw(n, 0);
    ID3D11CommandList* cl = nullptr;
    if (SUCCEEDED(dc->FinishCommandList(FALSE, &cl))) { imm->ExecuteCommandList(cl, TRUE); cl->Release(); }
    dc->Release();
}

static XrFrameState g_xrFrameState = { XR_TYPE_FRAME_STATE };
static bool g_xrFrameBegun;
static bool g_haveLastProj, g_haveLastTheater, g_haveLastWrist, g_wasStereo;
static XrCompositionLayerProjectionView g_lastProjViews[2];
static XrCompositionLayerQuad g_lastTheaterQuad, g_lastWristQuad;

static void ResetFrameLifecycle()
{
    g_xrFrameBegun = false;
    g_haveLastProj = g_haveLastTheater = g_haveLastWrist = false;
}

static std::atomic<int> g_detectedCtrl{ (int)kCtrlQuest };
static std::atomic<int> g_debugCtrlOverride{ -1 };
static std::atomic<int> g_debugBannerKind{ -1 };

static bool ContainsCI_VR(const char* hay, const char* needle)
{
    if (!hay || !needle || !*needle) return false;
    const size_t nl = strlen(needle);
    for (const char* p = hay; *p; p++) {
        size_t j = 0;
        while (j < nl && p[j] && tolower((unsigned char)p[j]) == tolower((unsigned char)needle[j])) j++;
        if (j == nl) return true;
    }
    return false;
}

VRControllerType VRDetectedController()
{
    int v = g_detectedCtrl.load(std::memory_order_relaxed);
    return (v >= kCtrlQuest && v < kCtrlCount) ? (VRControllerType)v : kCtrlQuest;
}

VRControllerType VRActiveController()
{
    int ov = g_debugCtrlOverride.load(std::memory_order_relaxed);
    if (ov >= kCtrlQuest && ov < kCtrlCount) return (VRControllerType)ov;
    if (g_cfg.controllerIcons >= kCtrlQuest && g_cfg.controllerIcons < kCtrlCount)
        return (VRControllerType)g_cfg.controllerIcons;
    return VRDetectedController();
}

void VRSetControllerOverride(int ctrl)
{
    if (ctrl < 0 || ctrl == kCtrlAuto) g_debugCtrlOverride.store(-1, std::memory_order_relaxed);
    else if (ctrl >= kCtrlQuest && ctrl < kCtrlCount) g_debugCtrlOverride.store(ctrl, std::memory_order_relaxed);
    GfxRefreshIcons();
}

void VRForceControlBanner(int kind)
{
    g_debugBannerKind.store(kind, std::memory_order_relaxed);
}

static bool TryQueryInteractionProfile(char prof[256])
{
    __try {
        PFN_xrGetCurrentInteractionProfile pGetProf = nullptr;
        PFN_xrPathToString pPathToStr = nullptr;
        if (XR_FAILED(xrGetInstanceProcAddr(xr.instance, "xrGetCurrentInteractionProfile", (PFN_xrVoidFunction*)&pGetProf)) || !pGetProf)
            return false;
        if (XR_FAILED(xrGetInstanceProcAddr(xr.instance, "xrPathToString", (PFN_xrVoidFunction*)&pPathToStr)) || !pPathToStr)
            return false;
        for (int h = 1; h >= 0; h--) {
            if (!xr.hand[h]) continue;
            XrInteractionProfileState st = { XR_TYPE_INTERACTION_PROFILE_STATE };
            if (XR_SUCCEEDED(pGetProf(xr.session, xr.hand[h], &st)) && st.interactionProfile != XR_NULL_PATH) {
                uint32_t outLen = 0;
                if (XR_SUCCEEDED(pPathToStr(xr.instance, st.interactionProfile, 256, &outLen, prof)) && prof[0])
                    return true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        prof[0] = 0;
    }
    return false;
}

static void DetectActiveController()
{
    if (!xr.instance || !xr.session) return;
    char sysName[XR_MAX_SYSTEM_NAME_SIZE] = {};
    if (xr.system) {
        XrSystemProperties sp = { XR_TYPE_SYSTEM_PROPERTIES };
        if (XR_SUCCEEDED(xrGetSystemProperties(xr.instance, xr.system, &sp)))
            strcpy_s(sysName, sizeof(sysName), sp.systemName);
    }
    char prof[256] = {};
    if (!ContainsCI_VR(sysName, "MockXR")) {
        TryQueryInteractionProfile(prof);
    }

    VRControllerType det = kCtrlQuest;
    if (ContainsCI_VR(prof, "valve/index")) det = kCtrlIndex;
    else if (ContainsCI_VR(prof, "microsoft/motion") || ContainsCI_VR(prof, "htc/vive") || ContainsCI_VR(prof, "hp/mixed_reality")) det = kCtrlWMR;
    else if (ContainsCI_VR(prof, "playstation") || ContainsCI_VR(prof, "psvr") ||
             ContainsCI_VR(sysName, "psvr") || ContainsCI_VR(sysName, "playstation") || ContainsCI_VR(sysName, "sense")) det = kCtrlPSVR2;
    else if (ContainsCI_VR(prof, "pico") || ContainsCI_VR(prof, "bytedance") || ContainsCI_VR(sysName, "pico")) det = kCtrlPico;
    else if (ContainsCI_VR(prof, "oculus/touch") || ContainsCI_VR(prof, "meta/touch") ||
             ContainsCI_VR(sysName, "quest") || ContainsCI_VR(sysName, "oculus") || ContainsCI_VR(sysName, "rift")) det = kCtrlQuest;

    g_ctrlProfileQueried.store(true, std::memory_order_relaxed);
    int prev = g_detectedCtrl.exchange((int)det, std::memory_order_relaxed);
    if (prev != (int)det || prof[0]) {
        static char s_lastLoggedProf[256] = {};
        if (prev != (int)det || strcmp(s_lastLoggedProf, prof) != 0) {
            strcpy_s(s_lastLoggedProf, sizeof(s_lastLoggedProf), prof);
            Log("vr: controller profile='%s' system='%s' -> %s", prof[0] ? prof : "(none)", sysName[0] ? sysName : "(none)", VRControllerTypeName(det));
            if (prev != (int)det) GfxRefreshIcons();
        }
    }
}

static void PollEvents()
{
    XrEventDataBuffer ev = { XR_TYPE_EVENT_DATA_BUFFER };
    while (xrPollEvent(xr.instance, &ev) == XR_SUCCESS) {
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            auto* s = (XrEventDataSessionStateChanged*)&ev;
            xr.state = s->state;
            Log("vr: session state %d", (int)s->state);
            if (s->state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi = { XR_TYPE_SESSION_BEGIN_INFO };
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                xr.running = XR_SUCCEEDED(xrBeginSession(xr.session, &bi));
                if (xr.running) DetectActiveController();
            } else if (s->state == XR_SESSION_STATE_FOCUSED) {
                DetectActiveController();
            } else if (s->state == XR_SESSION_STATE_STOPPING) {
                xrEndSession(xr.session);
                xr.running = false;
                ResetFrameLifecycle();
                std::lock_guard<std::mutex> lock(g_padMutex);
                g_pad.active = false;
            } else if (s->state == XR_SESSION_STATE_EXITING || s->state == XR_SESSION_STATE_LOSS_PENDING) {
                xr.running = false;
                xr.failed = true;   // keep the game running flat
                g_copyScratch.Reset();
                ResetFrameLifecycle();
            }
        } else if (ev.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
            DetectActiveController();
        } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            xr.running = false;
            xr.failed = true;
            g_copyScratch.Reset();
            ResetFrameLifecycle();
        }
        ev = { XR_TYPE_EVENT_DATA_BUFFER };
    }
}

// ---------------------------------------------------------------------------------------------
// Stereo rendering. In StereoPerFrame=1 (default), each game tick locates both eyes once at the
// current OpenXR frame's predictedDisplayTime and renders Left + Right from the identical world state;
// in StereoPerFrame=0 (AFR fallback), the game thread alternates one eye per tick.
#include <deque>

struct EyeFrame {
    int eye;
    XrPosef pose;            // the pose the game draws the eye with (LevelView: without the head's roll)
    XrPosef submitPose;      // the headset's exact unmodified pose from xrLocateViews (submitted to xrEndFrame)
    XrQuaternionf real;      // the head's real orientation (same as submitPose.orientation)
    XrFovf fov;              // UE3's rendered symmetric frustum (used by helpers/debug)
    XrFovf submitFov;        // the headset's exact unmodified eye FOV from xrLocateViews (submitted to xrEndFrame)
    float renderTanH = 1.0f; // tan(half horizontal FOV) rendered by UE3
    float renderTanV = 1.0f; // tan(half vertical FOV) rendered by UE3
    float roll = 0.0f;       // roll removed by LevelOrientation (radians)
    XrTime time;             // display time the pose (and the hands the game aimed with) was predicted for
    float hudScale = 1.0f;   // the frustum's width over the one without the roll (VRHudProjectScale)
};
static std::mutex g_stereoMutex;
static std::deque<EyeFrame> g_pending;          // render thread: eye frames in the order their images will come
static EyeFrame g_tickEyes[2];                  // single-thread rendering: eye(s) located in this game tick
static int g_tickEyeCount, g_tickEyeNext;
static long g_tickEyeFrame = -1;                // ... and that tick (GameFrameCount), -1 once consumed
static std::atomic<float> g_aspect{ 16.0f / 9.0f };
static int g_nextEye;
static EyeFrame g_eyeDone[2];
static bool g_eyeHave[2];

bool VRIsRunning() { return xr.running; }
bool VRIsRunningOrFake() { return xr.running || g_cfg.fakeHmd; }
bool VRFlatOverlayOpen() { return false; }

// Debug: synthetic head pose (no headset needed) to verify the camera path. Yaw/pitch come from the
// debug script ("fakehead <yawDeg> <pitchDeg>").
float g_fakeHeadYaw, g_fakeHeadPitch, g_fakeHandYaw, g_fakeHandPitch;

static bool FakeHeadView(VREyeView& out)
{
    int eye = g_nextEye;
    g_nextEye ^= 1;
    // OpenXR yaw is about +Y; positive yaw turns left. Pitch about +X; positive pitch looks up.
    float hy = -g_fakeHeadYaw * 0.0174533f * 0.5f, hp = g_fakeHeadPitch * 0.0174533f * 0.5f;
    // q = qYaw * qPitch
    float cy = cosf(hy), sy = sinf(hy), cp = cosf(hp), sp = sinf(hp);
    out.qx = cy * sp; out.qy = sy * cp; out.qz = -sy * sp; out.qw = cy * cp;
    out.eye = eye;
    out.px = eye ? 0.032f : -0.032f; out.py = 0.0f; out.pz = 0.0f;
    out.renderFovDeg = 100.0f;
    // Fake right hand: aims g_fakeHandYaw degrees right of the head, held low and to the right.
    out.aim[0] = { true, -0.2f, -0.3f, -0.35f, 0.0f, 0.0f, 0.0f, 1.0f };   // left hand: low, left, forward
    float ay = -g_fakeHandYaw * 0.0174533f * 0.5f, ap = g_fakeHandPitch * 0.0174533f * 0.5f;
    float hcy = cosf(ay), hsy = sinf(ay), hcp = cosf(ap), hsp = sinf(ap);
    out.aim[1] = { true, 0.2f, -0.3f, -0.3f, hcy * hsp, hsy * hcp, -hsy * hsp, hcy * hcp };
    // grips: a little behind the aim origins
    out.grip[0] = out.aim[0]; out.grip[0].pz += 0.08f;
    out.grip[1] = out.aim[1]; out.grip[1].pz += 0.08f;
    return true;
}

static volatile DWORD g_lastStereoTick;
static std::atomic<float> g_hudProjScale{ 1.0f };

// LevelView widens the eyes' frustum to cover the roll-turned eyes, and the game draws names and markers at a fixed
// size in pixels: they grew and shrank with the head's roll. Their positions are projected as for the frustum
// without the roll (game.cpp spreads Canvas Project's results about the centre by this) and the eyes' HUD layer is
// drawn shrunk back by the same amount, so they keep both their place and their size.
float VRHudProjectScale() { return g_hudProjScale.load(); }
volatile long g_vrViewFailures;   // game frames that wanted an eye view but got none (logged by game.cpp)

// The eye the next stereo game frame will render, if stereo views are being produced right now.
bool VRNextStereoEye(int& eye)
{
    eye = g_cfg.stereoPerFrame ? 0 : g_nextEye;   // both eyes per frame: every frame is a whole pair
    return GetTickCount() - g_lastStereoTick < 250;
}

// LevelView: the orientation without the head's roll (yaw and pitch kept), and the roll taken off (radians, about
// the view's +Z: tangent (x, y) of the real view is (x cos - y sin, x sin + y cos) in the levelled one). The game
// draws the eye levelled and the runtime turns the image back by the roll, so what the game draws flat on the
// screen (names over teammates, waypoints) stays level with the world. Looking nearly straight up or down the roll
// is kept: there the yaw is not defined.
static XrQuaternionf LevelOrientation(const XrQuaternionf& q, float& roll)
{
    float fx = -2 * (q.x * q.z + q.y * q.w), fy = -2 * (q.y * q.z - q.x * q.w), fz = -(1 - 2 * (q.x * q.x + q.y * q.y));
    float yaw = atan2f(-fx, -fz), pitch = asinf(std::max(-1.0f, std::min(1.0f, fy)));
    XrQuaternionf level = QuatMul({ 0, sinf(yaw * 0.5f), 0, cosf(yaw * 0.5f) }, { sinf(pitch * 0.5f), 0, 0, cosf(pitch * 0.5f) });
    XrQuaternionf rel = QuatMul(QuatConj(level), q);   // about +Z only
    roll = 2.0f * atan2f(rel.z, rel.w);
    if (roll > 3.14159265f) roll -= 6.2831853f;
    if (roll < -3.14159265f) roll += 6.2831853f;
    float k = std::max(0.0f, std::min(1.0f, (sqrtf(fx * fx + fz * fz) - 0.1f) / 0.15f));   // 1 below ~80 degrees up/down
    roll *= k;
    return QuatMul(q, { 0, 0, -sinf(roll * 0.5f), cosf(roll * 0.5f) });
}

// Locates both eyes for the coming frame(s); fills `out` for each requested eye (in order) and queues the eye
// frames for the present thread. Hands are located once and shared.
static bool LocateEyes(const int* eyes, int count, VREyeView* out)
{
    if (g_cfg.fakeHmd) {
        g_lastStereoTick = GetTickCount();
        g_hudProjScale = 1.0f;
        for (int i = 0; i < count; i++) { g_nextEye = eyes[i]; FakeHeadView(out[i]); }
        g_nextEye = eyes[count - 1] ^ 1;
        return true;
    }
    if (g_cfg.vrMode != 1 || !xr.running || !g_lastDisplayTime.load()) return false;
    XrViewLocateInfo li = { XR_TYPE_VIEW_LOCATE_INFO };
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = g_lastDisplayTime.load();
    li.space = xr.localSpace;
    UpdateStageFloor(li.displayTime);
    XrViewState vs = { XR_TYPE_VIEW_STATE };
    XrView views[2] = { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } };
    uint32_t n = 0;
    if (XR_FAILED(xrLocateViews(xr.session, &li, &vs, 2, &n, views)) || n != 2 ||
        !(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {
        g_vrViewFailures++;
        return false;
    }

    // Symmetric frustum covering both eyes' FOV at the back buffer's aspect ratio (levelled: the eyes' FOV turned
    // by the roll taken off)
    float aspect = g_aspect.load();
    float tanH = 0.0f, tanV = 0.0f;
    XrQuaternionf level[2];
    float rolls[2] = {};
    float maxRoll = 0.0f;
    for (int e = 0; e < 2; e++) {
        const XrView& v = views[e];
        float roll = 0.0f;
        level[e] = g_cfg.levelView ? LevelOrientation(v.pose.orientation, roll) : v.pose.orientation;
        rolls[e] = roll;
        maxRoll = std::max(maxRoll, fabsf(roll));
        float c = cosf(roll), sn = sinf(roll);
        float xs[2] = { tanf(v.fov.angleLeft), tanf(v.fov.angleRight) }, ys[2] = { tanf(v.fov.angleDown), tanf(v.fov.angleUp) };
        for (float x : xs)
            for (float y : ys) {
                tanH = std::max(tanH, fabsf(x * c - y * sn));
                tanV = std::max(tanV, fabsf(x * sn + y * c));
            }
    }
    tanH = std::max(tanH, tanV * aspect) * g_cfg.fovScale;
    float half = atanf(tanH);
    if (half > 1.39f) half = 1.39f;   // ~160 degrees total
    tanH = tanf(half);
    // the same without the roll: what the HUD's markers are drawn for
    float tanH0 = 0.0f, tanV0 = 0.0f;
    for (int e = 0; e < 2; e++) {
        tanH0 = std::max(tanH0, std::max(fabsf(tanf(views[e].fov.angleLeft)), fabsf(tanf(views[e].fov.angleRight))));
        tanV0 = std::max(tanV0, std::max(fabsf(tanf(views[e].fov.angleDown)), fabsf(tanf(views[e].fov.angleUp))));
    }
    tanH0 = tanf(std::min(atanf(std::max(tanH0, tanV0 * aspect) * g_cfg.fovScale), 1.39f));
    float hudScale = g_cfg.levelView && g_cfg.hudMarkersInEyes && tanH0 > 0.01f ? std::max(1.0f, tanH / tanH0) : 1.0f;
    g_hudProjScale = hudScale;

    g_nextEye = eyes[count - 1] ^ 1;
    g_lastStereoTick = GetTickCount();
    VREyeView::Hand aim[2], grip[2];
    for (int h = 0; h < 2; h++) {
        XrPosef p;
        aim[h].valid = LocateHand(xr.aimSpace[h], li.displayTime, p);
        if (aim[h].valid) aim[h] = { true, p.position.x, p.position.y, p.position.z, p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w };
        grip[h].valid = LocateHand(xr.gripSpace[h], li.displayTime, p);
        if (grip[h].valid) grip[h] = { true, p.position.x, p.position.y, p.position.z, p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w };
    }
    // the gun hand holds the gun as set with GunGrip (or frozen while adjusting it)
    XrPosef ra;
    XrVector3f rg;
    int gh = GunIdx();
    if (aim[gh].valid && LocateRightAim(li.displayTime, ra, &rg)) {
        GunPoseApply(ra, rg);   // as the gun is held (with both hands, a virtual stock, smoothed)
        aim[gh] = { true, ra.position.x, ra.position.y, ra.position.z, ra.orientation.x, ra.orientation.y, ra.orientation.z, ra.orientation.w };
        grip[gh].px = rg.x; grip[gh].py = rg.y; grip[gh].pz = rg.z;
    }
    bool singleThread = GameSingleThreadRender();
    if (singleThread) {
        std::lock_guard<std::mutex> lock(g_stereoMutex);
        g_tickEyeCount = 0;
        g_tickEyeNext = 0;
        g_tickEyeFrame = GameFrameCount();
    }
    for (int i = 0; i < count; i++) {
        int eye = eyes[i];
        EyeFrame f;
        f.eye = eye;
        f.submitPose = views[eye].pose;
        f.pose = views[eye].pose;
        f.real = f.pose.orientation;
        f.pose.orientation = level[eye];
        f.submitFov = views[eye].fov;
        f.renderTanH = tanH;
        f.renderTanV = tanH / aspect;
        f.roll = rolls[eye];
        f.time = li.displayTime;
        f.hudScale = hudScale;
        f.fov.angleLeft = -half;
        f.fov.angleRight = half;
        f.fov.angleUp = atanf(tanH / aspect);
        f.fov.angleDown = -f.fov.angleUp;
        if (singleThread) {
            // drawn and presented later in this same game tick (left eye on pass 1, right eye on pass 2)
            std::lock_guard<std::mutex> lock(g_stereoMutex);
            if (g_tickEyeCount < 2) g_tickEyes[g_tickEyeCount++] = f;
        } else {
            // Render thread: presents come a frame or two later, matched by order only. (Queueing only drawn frames,
            // trimming the queue or clearing it when the 3D view starts all broke the eye pairs on the real runtime.)
            std::lock_guard<std::mutex> lock(g_stereoMutex);
            g_pending.push_back(f);
            while (g_pending.size() > 4) g_pending.pop_front();   // presents fell behind (loading etc.)
        }
        if (g_cfg.logCameraSeq > 0) Log("seq: eye %d located (game frame %ld)", eye, GameFrameCount());
        VREyeView& o = out[i];
        o.eye = eye;
        o.px = f.pose.position.x; o.py = f.pose.position.y; o.pz = f.pose.position.z;
        o.qx = f.pose.orientation.x; o.qy = f.pose.orientation.y; o.qz = f.pose.orientation.z; o.qw = f.pose.orientation.w;
        o.renderFovDeg = half * 2.0f * 57.2957795f;
        for (int h = 0; h < 2; h++) { o.aim[h] = aim[h]; o.grip[h] = grip[h]; }
    }
    return true;
}

// Alternate-eye mode: one eye per game frame.
bool VRBeginGameFrame(VREyeView& out)
{
    int eye = g_nextEye;
    return LocateEyes(&eye, 1, &out);
}

// Both eyes from one game frame (the frame is drawn twice): left, then right.
bool VRBeginStereoPair(VREyeView& left, VREyeView& right)
{
    static const int eyes[2] = { 0, 1 };
    VREyeView v[2];
    if (!LocateEyes(eyes, 2, v)) return false;
    left = v[0];
    right = v[1];
    return true;
}

static void ResetStereo()
{
    std::lock_guard<std::mutex> lock(g_stereoMutex);
    g_pending.clear();
    g_tickEyeCount = g_tickEyeNext = 0;
    g_tickEyeFrame = -1;
    g_eyeHave[0] = g_eyeHave[1] = false;
    g_haveLastWrist = false;
}

static bool WaitAndBegin(XrFrameState& fs)
{
    XrFrameWaitInfo wi = { XR_TYPE_FRAME_WAIT_INFO };
    fs = { XR_TYPE_FRAME_STATE };
    {
        PerfScope pf(kPerfXrWait);
        if (XR_FAILED(xrWaitFrame(xr.session, &wi, &fs))) return false;
    }
    g_lastDisplayTime = fs.predictedDisplayTime;
    static bool fovSaved;   // (once a run: the headset's FOV for the render size of the next start)
    if (!fovSaved && fs.shouldRender) fovSaved = SaveHeadsetFov(fs.predictedDisplayTime);
    XrFrameBeginInfo bi = { XR_TYPE_FRAME_BEGIN_INFO };
    xrBeginFrame(xr.session, &bi);
    return true;
}

static bool ConsumeOrWaitFrame(XrFrameState& fs)
{
    DWORD tid = GameThreadId();
    if (g_xrFrameBegun && (!tid || GetCurrentThreadId() == tid)) {
        fs = g_xrFrameState;
        g_xrFrameBegun = false;
        return true;
    }
    return WaitAndBegin(fs);
}

// Overlays (null entries skipped) are drawn over the base layer in order.
static XrResult EndFrame(const XrFrameState& fs, const XrCompositionLayerBaseHeader* layer,
                         std::initializer_list<const XrCompositionLayerBaseHeader*> overlays = {})
{
    const XrCompositionLayerBaseHeader* layers[16];   // (OpenXR runtimes take at least 16)
    uint32_t n = 0;
    if (layer) layers[n++] = layer;
    for (auto* o : overlays) {
        if (!layer || !o || n >= 16) continue;
        if (o->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {   // a bad pose makes the runtime refuse the whole frame (black)
            XrPosef& p = ((XrCompositionLayerQuad*)o)->pose;
            XrQuaternionf& q = p.orientation;
            float l = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
            if (!_finite(l) || l < 0.5f || l > 1.5f || !_finite(p.position.x + p.position.y + p.position.z)) {
                static DWORD logged;
                if (GetTickCount() - logged > 2000) { logged = GetTickCount(); Log("vr: overlay %u dropped: bad pose", n); }
                continue;
            }
            q = { q.x / l, q.y / l, q.z / l, q.w / l };
        }
        layers[n++] = o;
    }
    XrFrameEndInfo ei = { XR_TYPE_FRAME_END_INFO };
    ei.displayTime = fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = n;
    ei.layers = n ? layers : nullptr;
    XrResult r;
    {
        PerfScope pf(kPerfXrEnd);
        r = xrEndFrame(xr.session, &ei);
    }
    static DWORD logged;
    if (XR_FAILED(r) && GetTickCount() - logged > 2000) { logged = GetTickCount(); Log("vr: xrEndFrame failed %d (%u layers)", (int)r, n); }
    return r;
}

// Closes an OpenXR frame begun at the start of a tick when that tick produced no fresh submission (loading / pause transition),
// repeating the most recently released swapchain image so the headset never flashes black.
static void FinishUnsubmittedFrame(const XrFrameState& fs)
{
    if (!fs.shouldRender) { EndFrame(fs, nullptr); return; }
    if (g_wasStereo && g_haveLastProj && g_eyes[0].sc && g_eyes[1].sc) {
        XrCompositionLayerProjection proj = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
        proj.space = xr.localSpace;
        proj.viewCount = 2;
        proj.views = g_lastProjViews;
        EndFrame(fs, (XrCompositionLayerBaseHeader*)&proj,
                 { g_haveLastWrist ? (XrCompositionLayerBaseHeader*)&g_lastWristQuad : nullptr });
    } else if (g_haveLastTheater && g_theater.sc) {
        EndFrame(fs, (XrCompositionLayerBaseHeader*)&g_lastTheaterQuad);
    } else {
        EndFrame(fs, nullptr);
    }
}

// Standard OpenXR frame lifecycle: wait + begin + sync input at the very start of the engine tick (before UE3
// measures GDeltaTime), so the HMD paces the tick, input has zero tick lag, and xrLocateViews + both eye renders
// use THIS frame's predictedDisplayTime rather than the previous frame's.
void VRBeginTick()
{
    if (!g_cfg.vrEnabled || !g_cfg.stereoPerFrame || !GameSingleThreadRender()) return;
    DWORD tid = GameThreadId();
    if (!tid || GetCurrentThreadId() != tid) return;
    if (xr.failed || !xr.session) return;
    if (g_xrFrameBegun) {
        if (xr.running) FinishUnsubmittedFrame(g_xrFrameState);
        g_xrFrameBegun = false;
    }
    PollEvents();
    if (!xr.running) { ResetStereo(); return; }
    if (WaitAndBegin(g_xrFrameState)) {
        g_xrFrameBegun = true;
        UpdateInput();
    }
}

// ---------------------------------------------------------------------------------------------
// Floating HUD: the game's HUD (split off by d3dtrace.cpp) on a panel in front of the player that follows
// the head with some lag, like a helmet display that settles where you look.
static ID3D11ShaderResourceView* g_frameHud[kHudLayers];   // HUD layers of the frame being presented (or null)
static Chain g_hudChain;
static bool g_hudHasImage;
static float g_hudYaw, g_hudPitch;             // smoothed panel direction (radians, OpenXR LOCAL)
static bool g_hudPoseInit;
static LARGE_INTEGER g_hudLastT;

static bool CopyHud(ID3D11ShaderResourceView* srv, ID3D11ShaderResourceView* subs)
{
    ID3D11ShaderResourceView* ref = srv ? srv : subs;
    if (!ref) return false;
    ID3D11Resource* r = nullptr;
    ref->GetResource(&r);
    UINT w = 0, h = 0;
    ID3D11Texture2D* t = nullptr;
    if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t))) {
        D3D11_TEXTURE2D_DESC d;
        t->GetDesc(&d);
        w = d.Width;
        h = d.Height;
        t->Release();
    }
    SafeRelease(r);
    if (!w) return false;
    UINT cw = w, ch = h;
    if (IsLowVirtualMemory() && (cw > 1024 || ch > 1024)) {
        if (cw >= ch) {
            ch = std::max(4u, (UINT)((uint64_t)h * 1024 / w) & ~3u);
            cw = 1024;
        } else {
            cw = std::max(4u, (UINT)((uint64_t)w * 1024 / h) & ~3u);
            ch = 1024;
        }
    }
    if (!g_hudChain.sc || g_hudChain.width != cw || g_hudChain.height != ch)
        if (!CreateChain(g_hudChain, cw, ch)) return false;
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrAcquireSwapchainImage(g_hudChain.sc, &ai, &idx))) return false;
    xrWaitSwapchainImage(g_hudChain.sc, &wi);
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    if (srv) {
        xr.blit.Draw(xr.device, imm, srv, g_hudChain.rtvs[idx], cw, ch, xr.linearize, true);
    }
    if (subs && g_cfg.subtitleLayer && g_cfg.subtitleScale > 0.05f) {
        // Stage 5.4: composite post-HUD subtitles cleanly scaled about bottom-center (panel itself untouched)
        float k = std::max(0.5f, std::min(2.5f, g_cfg.subtitleScale));
        float ax = 0.5f * (float)cw, ay = 0.93f * (float)ch;
        D3D11_VIEWPORT vp = { ax - ax * k, ay - ay * k, (float)cw * k, (float)ch * k, 0.0f, 1.0f };
        xr.blit.Draw(xr.device, imm, subs, g_hudChain.rtvs[idx], cw, ch, xr.linearize, true,
                     nullptr, true, false, 1.0f, nullptr, &vp, !srv);
    }
    // Embed Destroyer Boss Fight HUD directly into the native top-center HUD layer (no detached floating VR quad!)
    {
        VrNetBossPkt bst;
        bool bIsBoss = false;
        if (BossModeGetHudState(bst, bIsBoss)) {
            static ID3D11Device* s_bhDev = nullptr;
            static ID3D11Texture2D* s_bhTex = nullptr;
            static ID3D11ShaderResourceView* s_bhSrv = nullptr;
            static std::vector<uint32_t> s_bhPx;
            if (s_bhDev != xr.device) {
                SafeRelease(s_bhSrv); SafeRelease(s_bhTex);
                s_bhDev = xr.device;
                D3D11_TEXTURE2D_DESC td = { 512, 160, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 },
                                            D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
                if (SUCCEEDED(xr.device->CreateTexture2D(&td, nullptr, &s_bhTex)))
                    xr.device->CreateShaderResourceView(s_bhTex, nullptr, &s_bhSrv);
            }
            if (s_bhTex && s_bhSrv) {
                extern void RenderBossHudPixelsFwd(std::vector<uint32_t>& px, UINT W, UINT H, const VrNetBossPkt& st, bool isBoss, bool rgba);
                RenderBossHudPixelsFwd(s_bhPx, 512, 160, bst, bIsBoss, false);
                if (!s_bhPx.empty()) {
                    imm->UpdateSubresource(s_bhTex, 0, nullptr, s_bhPx.data(), 512 * 4, 0);
                    const float bw = (float)cw * 0.34f;
                    const float bh = bw * (160.0f / 512.0f);
                    D3D11_VIEWPORT vp = { ((float)cw - bw) * 0.5f, (float)ch * 0.03f, bw, bh, 0.0f, 1.0f };
                    xr.blit.Draw(xr.device, imm, s_bhSrv, g_hudChain.rtvs[idx], cw, ch, xr.linearize, true,
                                 nullptr, true, false, 1.0f, nullptr, &vp, false);
                }
            }
        }
    }
    imm->Release();
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(g_hudChain.sc, &ri);
    return true;
}

// ---- Stage 5.1: Cybertronian Forearm Wrist Dock (Grenades & Pickups ONLY — no abilities) ----
static Chain g_wristDockChain;
static const UINT kWristDockW = 640, kWristDockH = 256;
static struct {
    int hover = -1;
    std::atomic<int> dbgForce{ 0 };   // 1 = force watch visible in front of player for MockXR inspection
    std::atomic<int> auditLeft{ 0 };  // >0 = log N visible frames of wrist pose stability
} g_wrist;

void VRDebugWrist(const char* arg)
{
    while (arg && *arg == ' ') arg++;
    if (!arg || !*arg || !_stricmp(arg, "status")) {
        Log("wrist: enabled=%d dbgForce=%d pv=%d veh=%d tur=%d setup=%d wheel=%d hover=%d holster=%d hp=%.0f%%",
            g_cfg.wristMenu, g_wrist.dbgForce.load(), CameraPlayerView() ? 1 : 0, IKPawnIsVehicle() ? 1 : 0,
            WeaponsOnTurret() ? 1 : 0, g_setup.active ? 1 : 0, g_wheel.open ? 1 : 0,
            g_wrist.hover, g_wristEmptyRight.load() ? 1 : 0, CameraHealthFraction() * 100.0f);
    } else if (!_stricmp(arg, "audit")) {
        g_wrist.auditLeft.store(24, std::memory_order_relaxed);
        Log("wrist: audit armed for next 24 visible frames");
    } else if (!_stricmp(arg, "on") || !strcmp(arg, "1")) {
        g_wrist.dbgForce.store(1, std::memory_order_relaxed);
        Log("wrist: debug force display ON (enabled=%d pv=%d veh=%d tur=%d setup=%d wheel=%d)",
            g_cfg.wristMenu, CameraPlayerView() ? 1 : 0, IKPawnIsVehicle() ? 1 : 0,
            WeaponsOnTurret() ? 1 : 0, g_setup.active ? 1 : 0, g_wheel.open ? 1 : 0);
    } else if (!_stricmp(arg, "off") || !strcmp(arg, "0")) {
        g_wrist.dbgForce.store(0, std::memory_order_relaxed);
        Log("wrist: debug force display OFF");
    } else if (!_stricmp(arg, "grab")) {
        const int actH = GunIdx();
        g_wristDockHoverHand.store(actH, std::memory_order_relaxed);
        g_wristEmptyRight.store(true, std::memory_order_relaxed);
        xr.grenade = true;
        xr.grenadeHand = actH;
        xr.grenadeArmed = false;
        GrenadeGrab(actH);
        g_wristGrabFlashAt.store(GetTickCount(), std::memory_order_relaxed);
        VRSound(kSndTake);
        Log("vr: wrist dock grip-grab -> grenade in hand %d (debug)", actH);
    }
}

void VRDebugCutsceneMode(int mode)
{
    int m = mode < 0 ? 0 : (mode > 2 ? 2 : mode);
    g_cfg.cutsceneMode = m;
    wchar_t buf[16]; swprintf_s(buf, L"%d", m);
    WritePrivateProfileStringW(L"VR", L"CutsceneMode", buf, IniPath().c_str());
    g_setup.dirty = true;
    Log("vr: cutsceneMode -> %d (%s)", m, m == 0 ? "auto" : (m == 1 ? "1P" : "3P"));
}

static bool DrawWristDock(int hover, int curX, int curY, float flashU, int grenCount, const wchar_t* grenName, bool isMine, const wchar_t* grenCls, bool hasGrenInfo)
{
    const float hp = CameraHealthFraction();
    const int hpPct = (int)lroundf(hp * 100.0f);
    const int qx = curX >= 0 ? (curX & ~3) : -1, qy = curY >= 0 ? (curY & ~3) : -1;
    const int qFlash = (flashU > 0.01f) ? (int)(flashU * 10.0f) : 0;
    const uint32_t iconRev = g_gameIconRev.load(std::memory_order_relaxed);
    static int s_lastHover = -99, s_lastHp = -1, s_lastLang = -1, s_lastGren = -1, s_lastMine = -1, s_lastHasG = -1, s_lastQx = -99, s_lastQy = -99, s_lastFlash = -1;
    static uint32_t s_lastIconRev = 0;
    if (g_wristDockChain.sc && hover == s_lastHover && hpPct == s_lastHp && g_cfg.english == s_lastLang &&
        grenCount == s_lastGren && (isMine ? 1 : 0) == s_lastMine && (hasGrenInfo ? 1 : 0) == s_lastHasG &&
        qx == s_lastQx && qy == s_lastQy && qFlash == s_lastFlash && iconRev == s_lastIconRev)
        return true;
    s_lastHover = hover; s_lastHp = hpPct; s_lastLang = g_cfg.english; s_lastGren = grenCount; s_lastMine = isMine ? 1 : 0;
    s_lastHasG = hasGrenInfo ? 1 : 0; s_lastQx = qx; s_lastQy = qy; s_lastFlash = qFlash; s_lastIconRev = iconRev;

    const int W = (int)kWristDockW, H = (int)kWristDockH;
    static std::vector<uint32_t> px;
    px.assign((size_t)W * H, 0);
    const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    auto cl = [](float v) -> uint32_t { return v <= 0.0f ? 0u : v >= 255.0f ? 255u : (uint32_t)v; };
    auto pack = [&](float r, float g, float b, float a) -> uint32_t {
        uint32_t R = cl(r * a), G = cl(g * a), B = cl(b * a), A = cl(255.0f * a);
        return (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | (A << 24);
    };
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); };

    // Top live status bar (HP bar + Item/Grenade count) rendered with GDI
    BITMAPINFO bi = {};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), W, -52, 1, 32, BI_RGB };
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bmp) {
        HGDIOBJ ob = SelectObject(dc, bmp);
        memset(bits, 0, (size_t)W * 52 * 4);
        HBRUSH bg = CreateSolidBrush(RGB(10, 22, 32));
        HPEN pn = CreatePen(PS_SOLID, 2, RGB(50, 180, 220));
        HGDIOBJ obr = SelectObject(dc, bg), opn = SelectObject(dc, pn);
        RoundRect(dc, 28, 4, W - 28, 46, 10, 10);
        SelectObject(dc, opn); SelectObject(dc, obr); DeleteObject(bg); DeleteObject(pn);
        int barX0 = 46, barX1 = 350, barW = (int)((barX1 - barX0) * clamp01(hp));
        RECT track = { barX0, 14, barX1, 36 };
        HBRUSH trk = CreateSolidBrush(RGB(20, 36, 48)); FillRect(dc, &track, trk); DeleteObject(trk);
        COLORREF hpCol = hp < 0.30f ? RGB(240, 56, 48) : (hp < 0.60f ? RGB(255, 168, 42) : RGB(46, 224, 180));
        if (barW > 0) {
            RECT fill = { barX0, 14, barX0 + barW, 36 };
            HBRUSH fb = CreateSolidBrush(hpCol); FillRect(dc, &fill, fb); DeleteObject(fb);
        }
        HFONT f = CreateFontW(-21, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        HGDIOBJ of = SelectObject(dc, f);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(220, 245, 255));
        wchar_t lbl[64];
        if (hasGrenInfo) {
            swprintf_s(lbl, L"HP %d%%  |  %ls x%d", hpPct,
                       (grenName && grenName[0]) ? grenName : Tr(L"\x0413\x0420\x0410\x041D\x0410\x0422\x0410", L"GRENADE"), grenCount);
        } else {
            swprintf_s(lbl, L"HP %d%%  |  %ls", hpPct, Tr(L"\x041F\x0420\x0415\x0414\x041C\x0415\x0422\x042B", L"ITEMS"));
        }
        RECT trc = { 360, 8, W - 36, 42 };
        DrawTextW(dc, lbl, -1, &trc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        GdiFlush();
        const uint32_t* s = (const uint32_t*)bits;
        for (int y = 0; y < 52; y++) {
            for (int x = 28; x < W - 28; x++) {
                uint32_t v = s[y * W + x] & 0xFFFFFF;
                if (!v) continue;
                px[(size_t)y * W + x] = pack((float)((v >> 16) & 255), (float)((v >> 8) & 255), (float)(v & 255), 0.88f);
            }
        }
        SelectObject(dc, of); DeleteObject(f);
        SelectObject(dc, ob); DeleteObject(bmp);
    }
    DeleteDC(dc);

    const bool hasActiveItem = hasGrenInfo && (grenCount > 0);
    if (hasActiveItem) {
        // Single centered Cybertronian hex pickup dock with live game texture & count badge
        GameIconBitmap grenIc;
        const bool hasGrenTex = TryGetCachedGameIcon(ResolveGrenadeIconCandidates(grenCls, grenName, isMine), grenIc);
        const float iconHalfW = hasGrenTex
            ? std::min(38.0f, 38.0f * (float)std::max(1, grenIc.bx1 - grenIc.bx0 + 1) / (float)std::max(1, grenIc.by1 - grenIc.by0 + 1))
            : 38.0f;
        const float iconHalfH = hasGrenTex
            ? std::min(38.0f, 38.0f * (float)std::max(1, grenIc.by1 - grenIc.by0 + 1) / (float)std::max(1, grenIc.bx1 - grenIc.bx0 + 1))
            : 38.0f;
        const float cx = 320.0f, cy = 152.0f, iconCy = 138.0f, baseRad = 94.0f;
        const bool hov = (hover == 0);
        const float flash = (flashU > 0.01f) ? flashU : 0.0f;
        const float rad = hov ? (baseRad + 7.0f) : baseRad;
        const float ar = isMine ? 48.0f : 255.0f, ag = isMine ? 216.0f : 158.0f, ab = isMine ? 255.0f : 36.0f;
        const float br = (hov || flash > 0.1f) ? 255.0f : ar;
        const float bg = (hov || flash > 0.1f) ? 248.0f : ag;
        const float bb = (hov || flash > 0.1f) ? 225.0f : ab;
        const float apothem = rad * 0.8660254f;
        const int x0 = std::max(0, (int)(cx - rad - 16)), x1 = std::min(W - 1, (int)(cx + rad + 16));
        const int y0 = std::max(52, (int)(cy - apothem - 14)), y1 = std::min(H - 1, (int)(cy + apothem + 14));
        for (int y = y0; y <= y1; y++) {
            const float scan = (y & 4) ? 0.95f : 1.0f;
            const float dy = y + 0.5f - cy;
            const float idy = y + 0.5f - iconCy;
            for (int x = x0; x <= x1; x++) {
                const float dx = x + 0.5f - cx;
                const float sd = vricon::SdHexFlat(dx, dy, apothem);
                if (sd > 14.0f) continue;
                float r = 0, g = 0, b = 0, a = 0;
                if (sd < 0.0f) {
                    const float innerGlow = expf(sd / (hov ? 24.0f : 16.0f)) * (hov ? 0.72f : 0.42f);
                    const float baseFill = hov ? 0.26f : 0.11f;
                    r = (10.0f + ar * (baseFill + innerGlow) + 190.0f * flash) * scan;
                    g = (16.0f + ag * (baseFill + innerGlow) + 190.0f * flash) * scan;
                    b = (22.0f + ab * (baseFill + innerGlow) + 190.0f * flash) * scan;
                    a = clamp01(0.84f + innerGlow * 0.16f + flash * 0.16f);
                    if (hasGrenTex) {
                        const float scI = hov ? 1.08f : 1.0f;
                        const float u = 0.5f + dx / (2.0f * iconHalfW * scI);
                        const float v = 0.5f + idy / (2.0f * iconHalfH * scI);
                        if (u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f) {
                            float tr, tg, tb, ta;
                            SampleGameIconBilinear(grenIc, u, v, tr, tg, tb, ta);
                            if (ta > 0.02f) {
                                float gr = (255.0f * tr * 0.75f + ar * 0.25f);
                                float gg = (255.0f * tg * 0.75f + ag * 0.25f);
                                float gb = (255.0f * tb * 0.75f + ab * 0.25f);
                                if (hov) { gr = gr * 0.75f + 64.0f; gg = gg * 0.75f + 64.0f; gb = gb * 0.75f + 64.0f; }
                                r = r * (1.0f - ta) + gr * ta;
                                g = g * (1.0f - ta) + gg * ta;
                                b = b * (1.0f - ta) + gb * ta;
                                a = std::max(a, ta);
                            }
                        }
                    } else {
                        float dM = 10.0f, dA = 10.0f;
                        vricon::EvalIconSDF(kVRIcoBeltGrenade, dx / (rad * 0.50f), idy / (rad * 0.50f), dM, dA);
                        float ia = clamp01(0.5f - dA * 14.0f);
                        float im = clamp01(0.5f - dM * 14.0f);
                        if (ia > 0.01f) { r = r * (1 - ia) + ar * ia; g = g * (1 - ia) + ag * ia; b = b * (1 - ia) + ab * ia; a = std::max(a, ia); }
                        if (im > 0.01f) { r = r * (1 - im) + 250 * im; g = g * (1 - im) + 252 * im; b = b * (1 - im) + 255 * im; a = std::max(a, im); }
                    }
                }
                const float rim = clamp01(1.0f - fabsf(sd + 1.5f) / (hov ? 4.8f : 3.4f));
                const float outerBloom = sd >= 0.0f ? expf(-sd / (hov ? 7.0f : 5.0f)) * (hov ? 0.70f : 0.40f) : 0.0f;
                if (rim > 0.01f) {
                    r = r * (1.0f - rim) + br * rim; g = g * (1.0f - rim) + bg * rim; b = b * (1.0f - rim) + bb * rim;
                    a = std::max(a, rim * 0.99f);
                } else if (outerBloom > 0.01f) {
                    r = ar; g = ag; b = ab; a = outerBloom;
                }
                if (a > 0.01f) px[(size_t)y * W + x] = pack(std::min(255.0f, r), std::min(255.0f, g), std::min(255.0f, b), a);
            }
        }
    }

    // Crisp GDI text overlay: either item quantity + GRAB cue OR clean empty-dock banner
    {
        BITMAPINFO biL = {};
        biL.bmiHeader = { sizeof(BITMAPINFOHEADER), W, -(H - 52), 1, 32, BI_RGB };
        void* bL = nullptr;
        HDC dcL = CreateCompatibleDC(nullptr);
        HBITMAP bmpL = CreateDIBSection(dcL, &biL, DIB_RGB_COLORS, &bL, nullptr, 0);
        if (bmpL) {
            HGDIOBJ ob = SelectObject(dcL, bmpL);
            memset(bL, 0, (size_t)W * (H - 52) * 4);
            SetBkMode(dcL, TRANSPARENT);
            if (hasActiveItem) {
                HFONT fCnt = CreateFontW(-24, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
                HGDIOBJ of = SelectObject(dcL, fCnt);
                SetTextColor(dcL, hover == 0 ? RGB(255, 245, 200) : RGB(255, 224, 150));
                wchar_t cb[24]; swprintf_s(cb, L"x%d  [%ls]", grenCount, Tr(L"\x0425\x0412\x0410\x0422", L"GRAB"));
                RECT r3 = { 210, 128, 430, 168 };
                DrawTextW(dcL, cb, -1, &r3, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                SelectObject(dcL, of); DeleteObject(fCnt);
            } else {
                POINT pts[6] = { {110, 22}, {530, 22}, {584, 102}, {530, 182}, {110, 182}, {56, 102} };
                HBRUSH br = CreateSolidBrush(RGB(12, 22, 32));
                HPEN pn = CreatePen(PS_SOLID, 3, RGB(70, 122, 150));
                HGDIOBJ obr = SelectObject(dcL, br), opn = SelectObject(dcL, pn);
                Polygon(dcL, pts, 6);
                SelectObject(dcL, opn); SelectObject(dcL, obr); DeleteObject(br); DeleteObject(pn);
                HFONT fEmpty = CreateFontW(-34, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
                HGDIOBJ of = SelectObject(dcL, fEmpty);
                SetTextColor(dcL, RGB(176, 218, 238));
                RECT rc = { 90, 32, 550, 172 };
                DrawTextW(dcL, Tr(L"\x041D\x0415\x0422 \x041F\x0420\x0415\x0414\x041C\x0415\x0422\x041E\x0412", L"NO ITEMS"),
                          -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                SelectObject(dcL, of); DeleteObject(fEmpty);
            }
            GdiFlush();
            const uint32_t* s = (const uint32_t*)bL;
            for (int y = 0; y < H - 52; y++) {
                for (int x = 0; x < W; x++) {
                    uint32_t v = s[y * W + x] & 0xFFFFFF;
                    if (!v) continue;
                    px[(size_t)(y + 52) * W + x] = pack((float)((v >> 16) & 255), (float)((v >> 8) & 255), (float)(v & 255), 0.92f);
                }
            }
            SelectObject(dcL, ob); DeleteObject(bmpL);
        }
        DeleteDC(dcL);
    }

    // Live fingertip cursor reticle on the watch face
    if (qx >= 0 && qy >= 0 && qx < W && qy < H) {
        const int cr = 13;
        for (int y = std::max(0, qy - cr); y <= std::min(H - 1, qy + cr); y++)
            for (int x = std::max(0, qx - cr); x <= std::min(W - 1, qx + cr); x++) {
                float dist = hypotf((float)(x - qx), (float)(y - qy));
                float ca = std::max(clamp01(3.6f - dist), clamp01(1.8f - fabsf(dist - 9.5f)) * 0.85f);
                if (ca < 0.04f) continue;
                px[(size_t)y * W + x] = pack(255.0f, 250.0f, 235.0f, ca);
            }
    }

    if (!g_wristDockChain.sc && !CreateChain(g_wristDockChain, kWristDockW, kWristDockH)) return false;
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrAcquireSwapchainImage(g_wristDockChain.sc, &ai, &idx))) return false;
    xrWaitSwapchainImage(g_wristDockChain.sc, &wi);
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    imm->UpdateSubresource(g_wristDockChain.images[idx].texture, 0, nullptr, px.data(), kWristDockW * 4, 0);
    imm->Release();
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(g_wristDockChain.sc, &ri);
    return true;
}

static bool BuildWristDock(const XrPosef& head, XrTime time, XrCompositionLayerQuad& q)
{
    static DWORD s_watchMissAt = 0;
    static bool s_shown = false;
    auto resetWatch = [&](bool immediate = false) {
        s_shown = false;
        g_wristVisible.store(false, std::memory_order_relaxed);
        g_wristDockHoverHand.store(-1, std::memory_order_relaxed);
        if (immediate) {
            s_watchMissAt = 0;
            g_wristEmptyRight.store(false, std::memory_order_relaxed);
        } else if (g_wristEmptyRight.load(std::memory_order_relaxed) && !(xr.grenade && xr.grenadeHand == GunIdx())) {
            DWORD nw = GetTickCount();
            if (!s_watchMissAt) s_watchMissAt = nw ? nw : 1;
            if (nw - s_watchMissAt >= 180) {
                s_watchMissAt = 0;
                g_wristEmptyRight.store(false, std::memory_order_relaxed);
            }
        }
        g_wrist.hover = -1;
    };
    const bool forceDisp = (g_wrist.dbgForce.load(std::memory_order_relaxed) != 0);
    if ((!forceDisp && !g_cfg.wristMenu) || !CameraPlayerView() || IKPawnIsVehicle() || WeaponsOnTurret() || g_setup.active || g_wheel.open) {
        resetWatch(true);
        return false;
    }
    int grenCount = 0;
    wchar_t grenName[40] = {};
    wchar_t grenCls[48] = {};
    bool grenMine = false;
    bool hasGrenInfo = GrenadesGetInfo(grenCount, grenName, grenMine, grenCls);

    const int freeH = GunIdx() ^ 1;
    const int actH  = GunIdx();
    const float watchW = 0.172f, watchH = 0.072f;
    XrVector3f watchPos = {}, wR = {}, wU = {}, wN = {};
    float distGrip = 0.0f;
    int hov = -1, curX = -1, curY = -1;
    DWORD now = GetTickCount();

    if (forceDisp) {
        XrVector3f f = Rotate(head.orientation, { 0, 0, -1 });
        float l = sqrtf(f.x * f.x + f.z * f.z);
        f = l > 1e-3f ? XrVector3f{ f.x / l, 0, f.z / l } : XrVector3f{ 0, 0, -1 };
        watchPos = { head.position.x + f.x * 0.45f, head.position.y - 0.10f, head.position.z + f.z * 0.45f };
        wN = { -f.x, 0, -f.z }; wR = { wN.z, 0, -wN.x }; wU = { 0, 1, 0 };
        g_wristVisible.store(true, std::memory_order_relaxed);
    } else {
        XrPosef gFree, aFree, gAct;
        if (!time || !xr.gripSpace[freeH] || !xr.aimSpace[actH] ||
            !LocateHand(xr.gripSpace[freeH], time, gFree) || !LocateHand(xr.aimSpace[actH], time, gAct)) {
            resetWatch();
            return false;
        }
        // Align 0.00 deg parallel to the robot hand/forearm frame (aimSpace matches HandAimXR/HandAxesFor)
        // anchored at live zero-latency gripSpace position with zero game-thread IK pose mixing
        const XrQuaternionf handOri = (xr.aimSpace[freeH] && LocateHand(xr.aimSpace[freeH], time, aFree))
            ? aFree.orientation : gFree.orientation;
        const float backSign = (freeH == 0) ? -1.0f : 1.0f;
        XrVector3f wAxis = Rotate(handOri, { 0.0f, 0.0f, -1.0f });
        float axLen = sqrtf(wAxis.x * wAxis.x + wAxis.y * wAxis.y + wAxis.z * wAxis.z);
        if (axLen > 1e-4f) wAxis = { wAxis.x / axLen, wAxis.y / axLen, wAxis.z / axLen };
        wN = Rotate(handOri, { backSign * 0.9578f, 0.2873f, 0.0f });
        float dn = wN.x * wAxis.x + wN.y * wAxis.y + wN.z * wAxis.z;
        wN = { wN.x - wAxis.x * dn, wN.y - wAxis.y * dn, wN.z - wAxis.z * dn };
        float nl = sqrtf(wN.x * wN.x + wN.y * wN.y + wN.z * wN.z);
        if (nl > 1e-4f) wN = { wN.x / nl, wN.y / nl, wN.z / nl };
        watchPos = {
            gFree.position.x - wAxis.x * 0.018f + wN.x * 0.052f,
            gFree.position.y - wAxis.y * 0.018f + wN.y * 0.052f,
            gFree.position.z - wAxis.z * 0.018f + wN.z * 0.052f
        };
        distGrip = sqrtf((watchPos.x - gFree.position.x) * (watchPos.x - gFree.position.x) +
                         (watchPos.y - gFree.position.y) * (watchPos.y - gFree.position.y) +
                         (watchPos.z - gFree.position.z) * (watchPos.z - gFree.position.z));

        // Visibility check with angular hysteresis
        XrVector3f toHead = { head.position.x - watchPos.x, head.position.y - watchPos.y, head.position.z - watchPos.z };
        float wDist = sqrtf(toHead.x * toHead.x + toHead.y * toHead.y + toHead.z * toHead.z);
        if (wDist < 0.14f || wDist > 0.78f) { resetWatch(); return false; }
        XrVector3f toHeadN = { toHead.x / wDist, toHead.y / wDist, toHead.z / wDist };
        XrVector3f hFwd = Rotate(head.orientation, { 0, 0, -1 });
        float lookDot = -(toHeadN.x * hFwd.x + toHeadN.y * hFwd.y + toHeadN.z * hFwd.z);
        float faceDot = wN.x * toHeadN.x + wN.y * toHeadN.y + wN.z * toHeadN.z;
        const bool wasShown = s_shown;
        if (!s_shown) {
            if (lookDot < 0.45f || faceDot < 0.48f) { resetWatch(); return false; }
            s_shown = true;
        } else {
            if (lookDot < 0.34f || faceDot < 0.36f) { resetWatch(); return false; }
        }
        g_wristVisible.store(true, std::memory_order_relaxed);

        // Rigidly locked to OpenXR hand orientation (+wR along forearm, +wN dorsal normal, +wU = wN x wR);
        // keep upright relative to headUp with hysteresis so it never sits upside down in any wrist roll.
        XrVector3f headUp = Rotate(head.orientation, { 0.0f, 1.0f, 0.0f });
        wR = (freeH == 0) ? wAxis : XrVector3f{ -wAxis.x, -wAxis.y, -wAxis.z };
        wU = { wN.y * wR.z - wN.z * wR.y, wN.z * wR.x - wN.x * wR.z, wN.x * wR.y - wN.y * wR.x };
        float wul = sqrtf(wU.x * wU.x + wU.y * wU.y + wU.z * wU.z);
        if (wul > 1e-4f) wU = { wU.x / wul, wU.y / wul, wU.z / wul };
        const float upDot = wU.x * headUp.x + wU.y * headUp.y + wU.z * headUp.z;
        static bool s_flip[2] = {};
        if (!wasShown) {
            s_flip[freeH] = (upDot < 0.0f);
        } else {
            if (!s_flip[freeH] && upDot < -0.18f) s_flip[freeH] = true;
            else if (s_flip[freeH] && upDot > 0.18f) s_flip[freeH] = false;
        }
        if (s_flip[freeH]) {
            wR = { -wR.x, -wR.y, -wR.z };
            wU = { -wU.x, -wU.y, -wU.z };
        }

        XrVector3f actFwd = Rotate(gAct.orientation, { 0, 0, -1 });
        XrVector3f touchPt = { gAct.position.x + actFwd.x * 0.032f, gAct.position.y + actFwd.y * 0.032f, gAct.position.z + actFwd.z * 0.032f };
        float handToWatch = sqrtf((touchPt.x - watchPos.x) * (touchPt.x - watchPos.x) +
                                  (touchPt.y - watchPos.y) * (touchPt.y - watchPos.y) +
                                  (touchPt.z - watchPos.z) * (touchPt.z - watchPos.z));

        // Auto-holster right-hand gun when approaching wrist dock so right hand can grab items cleanly
        s_watchMissAt = 0;
        static DWORD s_nearSince = 0, s_farSince = 0;
        if (!g_wristEmptyRight.load(std::memory_order_relaxed)) {
            s_farSince = 0;
            if (handToWatch < 0.19f) {
                if (!s_nearSince) s_nearSince = now ? now : 1;
                if (now - s_nearSince >= 60) { g_wristEmptyRight.store(true, std::memory_order_relaxed); s_nearSince = 0; }
            } else s_nearSince = 0;
        } else if (!(xr.grenade && xr.grenadeHand == actH)) {
            s_nearSince = 0;
            if (handToWatch > 0.25f) {
                if (!s_farSince) s_farSince = now ? now : 1;
                if (now - s_farSince >= 200) { g_wristEmptyRight.store(false, std::memory_order_relaxed); s_farSince = 0; }
            } else s_farSince = 0;
        }

        XrVector3f d = { touchPt.x - watchPos.x, touchPt.y - watchPos.y, touchPt.z - watchPos.z };
        float lx = d.x * wR.x + d.y * wR.y + d.z * wR.z;
        float ly = d.x * wU.x + d.y * wU.y + d.z * wU.z;
        float lz = d.x * wN.x + d.y * wN.y + d.z * wN.z;
        if (lz > -0.025f && lz < 0.095f && fabsf(lx) < watchW * 0.56f && fabsf(ly) < watchH * 0.58f) {
            curX = (int)((lx / watchW + 0.5f) * (float)kWristDockW);
            curY = (int)((0.5f - ly / watchH) * (float)kWristDockH);
        }
        const bool overHex = (g_wrist.hover == 0)
            ? ((lz > -0.040f && lz < 0.110f && fabsf(lx) < watchW * 0.50f && fabsf(ly) < watchH * 0.62f) || (handToWatch < 0.165f))
            : ((lz > -0.025f && lz < 0.085f && fabsf(lx) < watchW * 0.40f && fabsf(ly) < watchH * 0.52f) || (handToWatch < 0.135f));
        if (overHex && hasGrenInfo && grenCount > 0) hov = 0;
        if (hov != g_wrist.hover) {
            g_wrist.hover = hov;
            if (hov >= 0) {
                VRHaptic(actH, 0.22f, 0.024f);
                VRHaptic(freeH, 0.12f, 0.018f);
                VRSound(kSndHover);
            }
        }
        g_wristDockHoverHand.store(hov == 0 ? actH : -1, std::memory_order_relaxed);
    }

    const DWORD grabFlashAt = g_wristGrabFlashAt.load(std::memory_order_relaxed);
    const float flashElapsed = (float)(now - grabFlashAt);
    const float flashU = (grabFlashAt && flashElapsed < 240.0f) ? (1.0f - flashElapsed / 240.0f) : 0.0f;
    if (!DrawWristDock(g_wrist.hover, curX, curY, flashU, grenCount, grenName, grenMine, grenCls, hasGrenInfo)) return false;
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_wristDockChain.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)kWristDockW, (int32_t)kWristDockH } };
    q.pose.orientation = BasisToQuat(wR, wU, wN);
    q.pose.position = watchPos;
    q.size = { watchW, watchH };
    if (g_wrist.auditLeft.load(std::memory_order_relaxed) > 0) {
        int rem = g_wrist.auditLeft.fetch_sub(1, std::memory_order_relaxed);
        static bool s_prevAudit = false;
        static XrVector3f s_prevP = {};
        static XrQuaternionf s_prevQ = {};
        float dPos = s_prevAudit ? sqrtf((watchPos.x - s_prevP.x) * (watchPos.x - s_prevP.x) +
                                         (watchPos.y - s_prevP.y) * (watchPos.y - s_prevP.y) +
                                         (watchPos.z - s_prevP.z) * (watchPos.z - s_prevP.z)) : 0.0f;
        float qDot = s_prevAudit ? fabsf(q.pose.orientation.x * s_prevQ.x + q.pose.orientation.y * s_prevQ.y +
                                         q.pose.orientation.z * s_prevQ.z + q.pose.orientation.w * s_prevQ.w) : 1.0f;
        float dAng = 2.0f * acosf(std::min(1.0f, qDot)) * 57.29578f;
        XrVector3f hUpOut = Rotate(head.orientation, { 0.0f, 1.0f, 0.0f });
        float upDotOut = wU.x * hUpOut.x + wU.y * hUpOut.y + wU.z * hUpOut.z;
        Log("wrist: audit[%d] pos=(%.4f %.4f %.4f) q=(%.4f %.4f %.4f %.4f) dPos=%.4f dAng=%.2f upDot=%.3f distGrip=%.4f hov=%d force=%d",
            25 - rem, watchPos.x, watchPos.y, watchPos.z,
            q.pose.orientation.x, q.pose.orientation.y, q.pose.orientation.z, q.pose.orientation.w,
            dPos, dAng, upDotOut, distGrip, g_wrist.hover, forceDisp ? 1 : 0);
        s_prevP = watchPos;
        s_prevQ = q.pose.orientation;
        s_prevAudit = (rem > 1);
    }
    return true;
}

// ---- Stage 5.3: Kenney Controller Icon Badge on active HUD button prompts ----
static bool BuildPromptIconBadge(XrCompositionLayerQuad& q)
{
    if (!g_cfg.promptIcons || !g_cfg.buttonHints || !xr.viewSpace || g_setup.active || !CameraPlayerView()) return false;
    int ico = HintsActiveGestureIcon(4200);
    if (ico <= (int)kVRIcoNone || ico >= (int)kVRIcoCount) return false;
    VRHardwareInput hw = (VRHardwareInput)HintsActiveHardwareInput(4200);
    if (hw == kHwNone)
        hw = vrprompt::HardwareInputForIconKind((VRIconKind)ico, g_cfg.gripUse != 0, g_cfg.gripAbilities != 0);
    const VRControllerType ctrl = VRActiveController();
    const int key = (ico & 0xFF) | (((int)hw & 0xFF) << 8) | (((int)ctrl & 0xFF) << 16);
    static Chain s_icoChain;
    static int s_uploadedKey = -1;
    const UINT S = 96;
    if (!s_icoChain.sc && !CreateChain(s_icoChain, S, S)) return false;
    if (key != s_uploadedKey) {
        std::vector<uint32_t> px;
        const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        const KenneyGlyphId gid = vrprompt::GlyphForHardwareInput(hw, ctrl);
        const char htag = vrprompt::HandTagForHardwareInput(hw, ctrl);
        vricon::RenderKenneyBadge(gid, (VRIconKind)ico, htag, (int)S, rgba, px);
        uint32_t idx = 0;
        XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
        XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO }; wi.timeout = XR_INFINITE_DURATION;
        if (XR_FAILED(xrAcquireSwapchainImage(s_icoChain.sc, &ai, &idx))) return false;
        xrWaitSwapchainImage(s_icoChain.sc, &wi);
        ID3D11DeviceContext* imm = nullptr;
        xr.device->GetImmediateContext(&imm);
        imm->UpdateSubresource(s_icoChain.images[idx].texture, 0, nullptr, px.data(), S * 4, 0);
        imm->Release();
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        xrReleaseSwapchainImage(s_icoChain.sc, &ri);
        s_uploadedKey = key;
    }
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.viewSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = s_icoChain.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)S, (int32_t)S } };
    q.pose = { { 0, 0, 0, 1 }, { 0.0f, -0.20f, -1.25f } };
    q.size = { 0.11f, 0.11f };
    return true;
}

static VRHardwareInput BannerTokenToHw(const wchar_t* tok, size_t len)
{
    auto eq = [&](const wchar_t* s) { return wcslen(s) == len && !_wcsnicmp(tok, s, len); };
    if (eq(L"LS"))  return kHwStickL;
    if (eq(L"RS"))  return kHwStickR;
    if (eq(L"RSV")) return kHwStickRVert;
    if (eq(L"A"))   return kHwBtnA;
    if (eq(L"B"))   return kHwBtnB;
    if (eq(L"X"))   return kHwBtnX;
    if (eq(L"Y"))   return kHwBtnY;
    if (eq(L"LT"))  return kHwTrigL;
    if (eq(L"RT"))  return kHwTrigR;
    if (eq(L"LG"))  return kHwGripL;
    if (eq(L"RG"))  return kHwGripR;
    if (eq(L"L3"))     return kHwStickLPress;
    if (eq(L"R3"))     return kHwStickRPress;
    if (eq(L"SWING"))  return kHwGestureSwing;
    if (eq(L"SPREAD")) return kHwGestureSpread;
    if (eq(L"WRIST"))  return kHwGestureWrist;
    if (eq(L"HAND"))   return kHwGestureHandAim;
    if (eq(L"LOOK"))   return kHwGestureLook;
    return kHwNone;
}

// Contextual VR control hints banner with inline Kenney controller icons:
// - Priority 1 (Amber warning): carrying a ripped heavy turret locks jump & transform until dropped.
// - Priority 2 (Cyan onboarding tip): shown once per session for each form/mode (Robot, Car, Tank, Jet, Mounted Turret).
// Hidden immediately whenever [HUD] ControlHints=0 or VR menu/weapon wheel is open.
static bool BuildControlHintBanner(XrCompositionLayerQuad& q)
{
    if (!g_cfg.controlHints || !xr.viewSpace || g_setup.active || WheelIsOpen() || !CameraInGameplay() || !CameraPlayerView())
        return false;

    const DWORD now = GetTickCount();
    const bool carryingTurret = !IKPawnIsVehicle() && WeaponsCarryingTurret();
    static Chain s_tipChain;
    static int s_lastKey = -1;
    static int s_lastMode = -1;
    static DWORD s_tipStartAt = 0;
    static uint32_t s_shownMask = 0;

    int mode = 0;   // 0=robot, 1=car, 2=jet, 3=mounted turret, 4=tank
    if (WeaponsOnTurret()) mode = 3;
    else if (IKPawnIsVehicle()) mode = IKVehicleIsJet() ? 2 : (IKVehicleIsTank() ? 4 : 1);

    if (mode != s_lastMode) {
        s_lastMode = mode;
        if (!(s_shownMask & (1u << mode))) {
            s_shownMask |= (1u << mode);
            s_tipStartAt = now ? now : 1;
        } else {
            s_tipStartAt = 0;
        }
    }

    int forced = g_debugBannerKind.load(std::memory_order_relaxed);
    int showKind = -1;   // 100 = ripped turret warning, 0..4 = one-time form onboarding tip
    if (forced >= 0) {
        showKind = forced;
    } else if (carryingTurret) {
        showKind = 100;
    } else if (s_tipStartAt && now - s_tipStartAt < 6500u) {
        showKind = mode;
    } else {
        s_tipStartAt = 0;
        return false;
    }

    const bool en = g_cfg.english != 0;
    const bool ga = g_cfg.gripAbilities != 0;
    const VRControllerType ctrl = VRActiveController();
    const int key = (showKind << 6) | ((int)ctrl << 2) | (en ? 1 : 0) | (ga ? 2 : 0);
    const UINT BW = 840, BH = 76;
    if (!s_tipChain.sc || s_lastKey != key) {
        const wchar_t* msg = L"";
        if (showKind == 100) {
            msg = en ? L"TURRET IN HANDS: jump & transform locked \x00B7 Hold {B} \x2192 gun/Empty Hand to drop"
                     : L"\x0422\x0423\x0420\x0415\x041B\x042C \x0412 \x0420\x0423\x041A\x0410\x0425: \x043F\x0440\x044B\x0436\x043E\x043A/\x0442\x0440\x0430\x043D\x0441\x0444. \x043E\x0442\x043A\x043B. \x00B7 \x0423\x0434\x0435\x0440\x0436. {B} \x2192 \x0441\x0431\x0440\x043E\x0441";
        } else if (showKind == 2) {
            msg = en ? L"JET: {LOOK} steer \x00B7 {RSV} alt \x00B7 {LT} boost \x00B7 {RT} fire \x00B7 {L3} robot"
                     : L"\x0421\x0410\x041C\x041E\x041B\x0401\x0422: {LOOK} \x043A\x0443\x0440\x0441 \x00B7 {RSV} \x0432\x044B\x0441\x043E\x0442\x0430 \x00B7 {LT} \x0431\x0443\x0441\x0442 \x00B7 {RT} \x043E\x0433\x043E\x043D\x044C \x00B7 {L3} \x0440\x043E\x0431\x043E\x0442";
        } else if (showKind == 3) {
            msg = en ? L"TURRET: {LG}{RG} handles \x00B7 {RT} fire \x00B7 {X} / Hold {B} dismount"
                     : L"\x0422\x0423\x0420\x0415\x041B\x042C: {LG}{RG} \x043F\x043E\x0440\x0443\x0447\x043D\x0438 \x00B7 {RT} \x043E\x0433\x043E\x043D\x044C \x00B7 {X} / {B} \x0441\x043B\x0435\x0437\x0442\x044C";
        } else if (showKind == 4) {
            msg = en ? L"TANK: {HAND} aim \x00B7 {LS} drive \x00B7 {LT} boost \x00B7 {RT} fire \x00B7 {L3} robot"
                     : L"\x0422\x0410\x041D\x041A: {HAND} \x043F\x0440\x0438\x0446\x0435\x043B \x00B7 {LS} \x0445\x043E\x0434 \x00B7 {LT} \x0431\x0443\x0441\x0442 \x00B7 {RT} \x043E\x0433\x043E\x043D\x044C \x00B7 {L3} \x0440\x043E\x0431\x043E\x0442";
        } else if (showKind == 1) {
            msg = en ? L"VEHICLE: {LOOK} steer \x00B7 {LT} boost \x00B7 {RT} fire \x00B7 {L3} robot"
                     : L"\x041C\x0410\x0428\x0418\x041D\x0410: {LOOK} \x043A\x0443\x0440\x0441 \x00B7 {LT} \x0431\x0443\x0441\x0442 \x00B7 {RT} \x043E\x0433\x043E\x043D\x044C \x00B7 {L3} \x0440\x043E\x0431\x043E\x0442";
        } else {
            msg = ga ? (en ? L"{LS} move \x00B7 {Y} weapon \x00B7 {LG}{RG} abilities \x00B7 {SWING} melee \x00B7 {L3}/{SPREAD} transform"
                           : L"{LS} \x0448\x0430\x0433 \x00B7 {Y} \x043E\x0440\x0443\x0436\x0438\x0435 \x00B7 {LG}{RG} \x0443\x043C\x0435\x043D\x0438\x044F \x00B7 {SWING} \x0443\x0434\x0430\x0440 \x00B7 {L3}/{SPREAD} \x0442\x0440\x0430\x043D\x0441\x0444.")
                     : (en ? L"Hold {B} weapons \x00B7 {B}/{R3} abilities \x00B7 {SWING} melee \x00B7 {Y}/{WRIST} grenade \x00B7 {L3}/{SPREAD} transform"
                           : L"\x0423\x0434\x0435\x0440\x0436. {B} \x043E\x0440\x0443\x0436\x0438\x0435 \x00B7 {B}/{R3} \x0443\x043C\x0435\x043D\x0438\x044F \x00B7 {SWING} \x0443\x0434\x0430\x0440 \x00B7 {Y}/{WRIST} \x0433\x0440\x0430\x043D\x0430\x0442\x0430");
        }

        struct BannerSeg { bool isIcon; std::wstring text; VRHardwareInput hw; int width; };
        std::vector<BannerSeg> segs;
        const int iconPx = 32;
        for (const wchar_t* p = msg; *p; ) {
            if (*p == L'{') {
                const wchar_t* e = wcschr(p + 1, L'}');
                if (e) {
                    VRHardwareInput hw = BannerTokenToHw(p + 1, (size_t)(e - (p + 1)));
                    if (hw != kHwNone) {
                        segs.push_back({ true, L"", hw, iconPx + 4 });
                        p = e + 1;
                        continue;
                    }
                }
            }
            const wchar_t* start = p;
            while (*p && *p != L'{') p++;
            if (p > start) segs.push_back({ false, std::wstring(start, (size_t)(p - start)), kHwNone, 0 });
        }

        BITMAPINFO bi = {};
        bi.bmiHeader = { sizeof(BITMAPINFOHEADER), (LONG)BW, -(LONG)BH, 1, 32, BI_RGB };
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp) { DeleteDC(dc); return false; }
        HGDIOBJ ob = SelectObject(dc, bmp);
        memset(bits, 0, (size_t)BW * BH * 4);
        const int c = 14;
        POINT pts[8] = { { c, 3 }, { (LONG)BW - c - 3, 3 }, { (LONG)BW - 3, 3 + c }, { (LONG)BW - 3, (LONG)BH - 3 - c },
                         { (LONG)BW - c - 3, (LONG)BH - 3 }, { c, (LONG)BH - 3 }, { 3, (LONG)BH - 3 - c }, { 3, 3 + c } };
        const bool warn = (showKind == 100);
        HBRUSH br = CreateSolidBrush(warn ? RGB(38, 22, 10) : RGB(10, 22, 34));
        HPEN pn = CreatePen(PS_SOLID, 3, warn ? RGB(255, 168, 46) : RGB(48, 205, 250));
        HGDIOBJ ob2 = SelectObject(dc, br), op2 = SelectObject(dc, pn);
        Polygon(dc, pts, 8);
        SelectObject(dc, op2); SelectObject(dc, ob2);
        DeleteObject(br); DeleteObject(pn);
        HFONT fn = CreateFontW(-23, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        HGDIOBJ of = SelectObject(dc, fn);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, warn ? RGB(255, 226, 155) : RGB(205, 244, 255));

        int totalW = 0;
        for (auto& seg : segs) {
            if (!seg.isIcon) {
                SIZE sz = {};
                GetTextExtentPoint32W(dc, seg.text.c_str(), (int)seg.text.size(), &sz);
                seg.width = sz.cx;
            }
            totalW += seg.width;
        }
        int curX = std::max(22, ((int)BW - totalW) / 2);
        struct IconSlot { int x; VRHardwareInput hw; };
        std::vector<IconSlot> iconSlots;
        for (const auto& seg : segs) {
            if (seg.isIcon) {
                iconSlots.push_back({ curX + 2, seg.hw });
            } else if (!seg.text.empty()) {
                RECT rc = { curX, 6, std::min((LONG)BW - 18, (LONG)(curX + seg.width + 4)), (LONG)BH - 6 };
                DrawTextW(dc, seg.text.c_str(), (int)seg.text.size(), &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            }
            curX += seg.width;
        }
        SelectObject(dc, of); DeleteObject(fn);
        GdiFlush();
        std::vector<uint32_t> px((size_t)BW * BH, 0);
        const uint32_t* src = (const uint32_t*)bits;
        const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        for (UINT yy = 0; yy < BH; yy++) {
            float scan = (yy & 2) ? 0.94f : 1.0f;
            for (UINT xx = 0; xx < BW; xx++) {
                uint32_t col = src[yy * BW + xx];
                if ((col & 0x00FFFFFF) == 0) continue;
                float a = 0.88f;
                uint32_t r = (uint32_t)(((col >> 16) & 0xFF) * a * scan);
                uint32_t g = (uint32_t)(((col >> 8) & 0xFF) * a * scan);
                uint32_t b = (uint32_t)((col & 0xFF) * a * scan);
                px[yy * BW + xx] = (rgba ? (r | (g << 8) | (b << 16)) : (b | (g << 8) | (r << 16))) | ((uint32_t)(255 * a) << 24);
            }
        }
        SelectObject(dc, ob); DeleteObject(bmp); DeleteDC(dc);
        const int iconY = ((int)BH - iconPx) / 2;
        for (const auto& sl : iconSlots) {
            KenneyGlyphId gid = vrprompt::GlyphForHardwareInput(sl.hw, ctrl);
            char htag = vrprompt::HandTagForHardwareInput(sl.hw, ctrl);
            vricon::BlitKenneyGlyphToPremul(px.data(), (int)BW, (int)BH, sl.x, iconY, iconPx, gid, htag, rgba);
        }
        if (!UploadRectChain(s_tipChain, BW, BH, px)) return false;
        s_lastKey = key;
    }

    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.viewSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = s_tipChain.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)BW, (int32_t)BH } };
    q.pose = { { 0, 0, 0, 1 }, { 0.0f, -0.255f, -1.32f } };
    q.size = { 0.72f, 0.065f };
    return true;
}

// ---- Stage 5.6: Head-locked peripheral red damage vignette on hits & low health (<40%) ----
static bool BuildDamageVignette(XrCompositionLayerQuad& q)
{
    if (!g_cfg.damageVignette || !xr.viewSpace || g_setup.active || !CameraPlayerView()) return false;
    const DWORD now = GetTickCount();
    const float hp = CameraHealthFraction();
    float lowA = 0.0f;
    if (hp > 0.0f && hp < 0.40f) {
        float t = (0.40f - hp) / 0.40f;
        lowA = 0.14f + 0.46f * t;
        if (hp < 0.25f) lowA += 0.08f * (0.5f + 0.5f * sinf((float)(now & 0xFFFF) * 0.0075f));
    }
    float hitA = 0.0f;
    const DWORD dmgAt = CameraLastDamageTick();
    if (dmgAt && now - dmgAt < 380) {
        float decay = 1.0f - (float)(now - dmgAt) / 380.0f;
        hitA = (0.22f + 0.36f * CameraLastDamageFrac()) * decay;
    }
    const float intensity = fminf(fmaxf(lowA, hitA), 0.72f);
    if (intensity < 0.02f) return false;
    static Chain s_vig;
    static float s_uploaded = -1.0f;
    static DWORD s_loggedAt = 0;
    const UINT S = 128;
    if (!s_vig.sc && !CreateChain(s_vig, S, S)) return false;
    if (fabsf(intensity - s_uploaded) >= 0.03f) {
        std::vector<uint32_t> pixels(S * S);
        const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        for (UINT y = 0; y < S; ++y) {
            float ny = ((y + 0.5f) / S) * 2.0f - 1.0f;
            for (UINT x = 0; x < S; ++x) {
                float nx = ((x + 0.5f) / S) * 2.0f - 1.0f;
                float r = sqrtf(nx * nx + ny * ny);
                float edge = fminf(fmaxf((r - 0.58f) / 0.52f, 0.0f), 1.0f);
                float a = edge * edge * intensity;
                uint32_t cr = (uint32_t)(190.0f * a), cg = (uint32_t)(12.0f * a), cb = (uint32_t)(12.0f * a), ca = (uint32_t)(255.0f * a);
                pixels[y * S + x] = (rgba ? (cr | (cg << 8) | (cb << 16)) : (cb | (cg << 8) | (cr << 16))) | (ca << 24);
            }
        }
        uint32_t idx = 0;
        XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
        XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO }; wi.timeout = XR_INFINITE_DURATION;
        if (XR_FAILED(xrAcquireSwapchainImage(s_vig.sc, &ai, &idx))) return false;
        xrWaitSwapchainImage(s_vig.sc, &wi);
        ID3D11DeviceContext* imm = nullptr;
        xr.device->GetImmediateContext(&imm);
        imm->UpdateSubresource(s_vig.images[idx].texture, 0, nullptr, pixels.data(), S * 4, 0);
        imm->Release();
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        xrReleaseSwapchainImage(s_vig.sc, &ri);
        s_uploaded = intensity;
        if (!s_loggedAt || now - s_loggedAt > 1500) {
            s_loggedAt = now;
            Log("vr: damage vignette active (intensity=%.2f hp=%.2f)", intensity, hp);
        }
    }
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.viewSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = s_vig.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)S, (int32_t)S } };
    q.pose = { { 0, 0, 0, 1 }, { 0, 0, -0.45f } };
    q.size = { 1.35f, 1.35f };
    return true;
}

static bool BuildHud(const XrPosef& headPose, XrCompositionLayerQuad& q)
{
    if (!g_hudHasImage) return false;
    // head yaw / pitch from the orientation (forward = -Z)
    const XrQuaternionf& o = headPose.orientation;
    float fx = -2 * (o.x * o.z + o.y * o.w), fy = -2 * (o.y * o.z - o.x * o.w), fz = -(1 - 2 * (o.x * o.x + o.y * o.y));
    float yaw = atan2f(-fx, -fz), pitch = asinf(std::max(-1.0f, std::min(1.0f, fy)));
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    float dt = g_hudPoseInit ? (float)(now.QuadPart - g_hudLastT.QuadPart) / freq.QuadPart : 0.0f;
    g_hudLastT = now;
    if (!g_hudPoseInit) { g_hudYaw = yaw; g_hudPitch = pitch; g_hudPoseInit = true; }
    float k = 1.0f - expf(-dt * g_cfg.hudFollowSpeed);
    float dy = yaw - g_hudYaw;
    while (dy > 3.14159265f) dy -= 6.2831853f;
    while (dy < -3.14159265f) dy += 6.2831853f;
    g_hudYaw += dy * k;
    g_hudPitch += (pitch - g_hudPitch) * k;

    float cy = cosf(g_hudYaw), sy = sinf(g_hudYaw), cp = cosf(g_hudPitch), sp = sinf(g_hudPitch);
    float d = g_cfg.hudDistance;
    // direction for yaw (about +Y, 0 = -Z) and pitch (positive = up)
    float dx = -sy * cp, dyv = sp, dz = -cy * cp;
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_hudChain.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)g_hudChain.width, (int32_t)g_hudChain.height } };
    q.pose.position = { headPose.position.x + dx * d, headPose.position.y + dyv * d, headPose.position.z + dz * d };
    // orientation: yaw about Y, then pitch about X (quad faces +Z, i.e. back towards the player)
    float hy = g_hudYaw * 0.5f, hp = g_hudPitch * 0.5f;
    float qy0 = sinf(hy), qw0 = cosf(hy), qx1 = sinf(hp), qw1 = cosf(hp);
    q.pose.orientation = { qw0 * qx1, qy0 * qw1, -qy0 * qx1, qw0 * qw1 };
    float w = g_cfg.hudWidth;
    q.size = { w, w * (float)g_hudChain.height / (float)g_hudChain.width };
    return true;
}

// ---------------------------------------------------------------------------------------------
// Destroyer 1v4 Boss Mode HUD (512x160; VR OpenXR quad pre-created outside xrBeginFrame + -flat D3D11 overlay)
static const UINT kBossHudW = 512, kBossHudH = 160;
static Chain g_bossHud;

static void RenderBossHudPixels(std::vector<uint32_t>& px, UINT W, UINT H, const VrNetBossPkt& st, bool isBoss, bool rgba)
{
    static DWORD s_lastDrawTick = 0;
    static uint32_t s_lastSig = 0;
    uint32_t sig = ((uint32_t)st.phase) | ((uint32_t)st.flags << 4) | ((uint32_t)st.armorIntactMask << 12) |
                   ((uint32_t)st.huntersAlive << 18) | ((uint32_t)(isBoss ? 1 : 0) << 23) |
                   ((uint32_t)((int)st.timeRemSec & 0x3FF) << 22);
    sig ^= (uint32_t)(int)st.bossHp * 2654435761u;
    sig ^= (uint32_t)(int)st.bossShield * 2246822519u;
    sig ^= (uint32_t)(int)st.fuelCellHp * 3266489917u;
    sig ^= (uint32_t)(int)(st.tankLockRemSec * 10.0f) * 668265263u;
    sig ^= (uint32_t)(int)(st.cdLaser * 10.0f) * 374761393u;
    float qteProg = 0.0f;
    int qteWant = -1;
    const bool showQte = !isBoss && BossModeGetGrabQteHud(qteProg, qteWant);
    if (showQte) {
        sig ^= ((uint32_t)(int)(qteProg * 100.0f) << 1) ^ ((uint32_t)(qteWant + 2) * 2654435761u);
    }
    DWORD now = GetTickCount();
    if (!px.empty() && sig == s_lastSig && (now - s_lastDrawTick) < (showQte ? 30u : 120u)) return;
    s_lastSig = sig;
    s_lastDrawTick = now;

    BITMAPINFO bi = {};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), (LONG)W, -(LONG)H, 1, 32, BI_RGB };
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) { DeleteDC(dc); return; }
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    memset(bits, 0, (size_t)W * H * 4);

    const bool aut = (st.flags & kVrBossAutobot) != 0;
    const bool inTank = (st.flags & kVrBossInTank) != 0;
    const COLORREF facBr = aut ? RGB(54, 178, 255) : RGB(188, 72, 255);
    const COLORREF facBg = aut ? RGB(14, 34, 58) : RGB(38, 16, 56);

    auto fillR = [&](int x0, int y0, int x1, int y1, COLORREF c) {
        if (x1 <= x0 || y1 <= y0) return;
        RECT r = { x0, y0, x1, y1 };
        HBRUSH br = CreateSolidBrush(c);
        FillRect(dc, &r, br);
        DeleteObject(br);
    };
    auto drawChamfer = [&](int x0, int y0, int x1, int y1, int c, COLORREF fill, COLORREF border, int penW) {
        POINT pts[8] = {
            { x0 + c, y0 }, { x1 - c, y0 }, { x1, y0 + c }, { x1, y1 - c },
            { x1 - c, y1 }, { x0 + c, y1 }, { x0, y1 - c }, { x0, y0 + c }
        };
        HBRUSH br = CreateSolidBrush(fill);
        HPEN pn = penW > 0 ? CreatePen(PS_SOLID, penW, border) : (HPEN)GetStockObject(NULL_PEN);
        HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pn);
        Polygon(dc, pts, 8);
        SelectObject(dc, op); SelectObject(dc, ob);
        DeleteObject(br); if (penW > 0) DeleteObject(pn);
    };

    // Frame + faction header
    drawChamfer(2, 2, (int)W - 2, (int)H - 2, 12, RGB(8, 14, 22), facBr, 2);
    fillR(12, 6, (int)W - 12, 34, facBg);

    HFONT hdrF = CreateFontW(-19, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    HFONT midF = CreateFontW(-17, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    HFONT smF  = CreateFontW(-15, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    SetBkMode(dc, TRANSPARENT);
    HGDIOBJ oldFont = SelectObject(dc, hdrF);

    wchar_t buf[128];
    const wchar_t* title = aut
        ? Tr(L"\x0410\x0412\x0422\x041E\x0411\x041E\x0422 \x0420\x0410\x0417\x0420\x0423\x0428\x0418\x0422\x0415\x041B\x042C", L"AUTOBOT DESTROYER")
        : Tr(L"\x0414\x0415\x0421\x0415\x041F\x0422\x0418\x041A\x041E\x041D \x0420\x0410\x0417\x0420\x0423\x0428\x0418\x0422\x0415\x041B\x042C", L"DECEPTICON DESTROYER");
    SetTextColor(dc, RGB(240, 248, 255));
    RECT rTitle = { 16, 7, 252, 33 };
    DrawTextW(dc, title, -1, &rTitle, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    // Role badge + Hunters alive + Timer
    fillR(256, 9, 326, 31, isBoss ? RGB(200, 68, 32) : RGB(28, 86, 130));
    SelectObject(dc, smF);
    SetTextColor(dc, RGB(255, 248, 220));
    RECT rRole = { 256, 9, 326, 31 };
    DrawTextW(dc, isBoss ? Tr(L"\x0411\x041E\x0421\x0421", L"BOSS") : Tr(L"\x041E\x0425\x041E\x0422\x041D\x0418\x041A", L"HUNTER"), -1, &rRole, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    int tSec = std::max(0, (int)ceilf(st.timeRemSec));
    swprintf_s(buf, Tr(L"\x041E\x0425\x041E\x0422.: %u/%u", L"HUNT: %u/%u"), (unsigned)st.huntersAlive, (unsigned)st.huntersTotal);
    SetTextColor(dc, RGB(180, 232, 252));
    RECT rH = { 334, 8, 434, 32 };
    DrawTextW(dc, buf, -1, &rH, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    swprintf_s(buf, L"%02d:%02d", tSec / 60, tSec % 60);
    SelectObject(dc, hdrF);
    SetTextColor(dc, (tSec > 0 && tSec <= 30) ? RGB(255, 92, 82) : RGB(255, 224, 130));
    RECT rTm = { 436, 7, (int)W - 14, 33 };
    DrawTextW(dc, buf, -1, &rTm, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

    // HP & Shield bar
    const int bx0 = 16, bx1 = (int)W - 16, by0 = 40, by1 = 66;
    fillR(bx0, by0, bx1, by1, RGB(18, 24, 34));
    float maxHp = st.bossMaxHp > 1.0f ? st.bossMaxHp : 4800.0f;
    float hpFrac = std::min(std::max(st.bossHp / maxHp, 0.0f), 1.0f);
    float maxShd = st.bossMaxShield > 1.0f ? st.bossMaxShield : (maxHp * 0.15f);
    float shdFrac = std::min(std::max(st.bossShield / maxShd, 0.0f), 1.0f);
    int hpEnd = bx0 + (int)((bx1 - bx0 - 4) * hpFrac);
    COLORREF hpCol = hpFrac < 0.25f ? RGB(235, 62, 54) : facBr;
    fillR(bx0 + 2, by0 + 2, std::max(bx0 + 2, hpEnd), by1 - 2, hpCol);
    if (shdFrac > 0.005f) {
        int shdW = (int)((bx1 - bx0 - 4) * 0.16f * shdFrac);
        fillR(bx0 + 2, by0 + 2, std::min(bx1 - 2, bx0 + 2 + shdW), by0 + 6, RGB(110, 238, 255));
    }
    SelectObject(dc, midF);
    SetTextColor(dc, RGB(255, 255, 255));
    if (st.bossShield >= 1.0f)
        swprintf_s(buf, L"HP %.0f / %.0f  (+SHD %.0f)", st.bossHp, maxHp, st.bossShield);
    else
        swprintf_s(buf, L"HP %.0f / %.0f", st.bossHp, maxHp);
    RECT rHp = { bx0 + 8, by0, bx1 - 8, by1 };
    DrawTextW(dc, buf, -1, &rHp, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    // Phase / Form row
    if (st.phase == kBossWaiting) {
        fillR(16, 74, (int)W - 16, 146, RGB(18, 30, 44));
        SelectObject(dc, hdrF);
        SetTextColor(dc, RGB(255, 200, 90));
        RECT rW = { 16, 74, (int)W - 16, 146 };
        DrawTextW(dc, Tr(L"\x041E\x0416\x0418\x0414\x0410\x041D\x0418\x0415 \x041F\x041E\x042F\x0412\x041B\x0415\x041D\x0418\x042F \x0411\x041E\x0421\x0421\x0410...", L"WAITING FOR BOSS DEPLOY..."), -1, &rW, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else if (st.phase == kBossDestroyerWin || st.phase == kBossHuntersWin) {
        bool dWin = (st.phase == kBossDestroyerWin);
        fillR(16, 74, (int)W - 16, 146, dWin ? RGB(42, 24, 62) : RGB(16, 48, 34));
        SelectObject(dc, hdrF);
        SetTextColor(dc, dWin ? RGB(255, 195, 82) : RGB(110, 255, 165));
        swprintf_s(buf, L"%ls  \x00B7  %ds",
            dWin ? Tr(L"\x0420\x0410\x0417\x0420\x0423\x0428\x0418\x0422\x0415\x041B\x042C \x041F\x041E\x0411\x0415\x0414\x0418\x041B!", L"DESTROYER WINS!")
                 : Tr(L"\x041E\x0425\x041E\x0422\x041D\x0418\x041A\x0418 \x041F\x041E\x0411\x0415\x0414\x0418\x041B\x0418!", L"HUNTERS WIN!"),
            tSec);
        RECT rEnd = { 16, 74, (int)W - 16, 146 };
        DrawTextW(dc, buf, -1, &rEnd, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else {
        // Middle row (y = 74..104): Armor pips (Robot) OR Fuel Cell bar (Tank), plus Tank Lockout banner
        if (inTank) {
            fillR(16, 76, 128, 102, RGB(44, 62, 26));
            SelectObject(dc, smF); SetTextColor(dc, RGB(215, 255, 130));
            RECT rF = { 16, 76, 128, 102 };
            DrawTextW(dc, Tr(L"\x0424\x041E\x0420\x041C\x0410: \x0422\x0410\x041D\x041A", L"FORM: TANK"), -1, &rF, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

            fillR(136, 76, (int)W - 16, 102, RGB(24, 24, 30));
            float fMax = st.fuelCellMaxHp > 1.0f ? st.fuelCellMaxHp : 1200.0f;
            float fFrac = std::min(std::max(st.fuelCellHp / fMax, 0.0f), 1.0f);
            fillR(138, 78, 138 + (int)(((int)W - 156) * fFrac), 100, RGB(255, 155, 36));
            SetTextColor(dc, RGB(255, 248, 225));
            swprintf_s(buf, Tr(L"\x0411\x0410\x041A (\x0423\x042F\x0417\x0412.): %.0f / %.0f", L"FUEL CELL: %.0f / %.0f"), st.fuelCellHp, fMax);
            RECT rFc = { 138, 76, (int)W - 18, 102 };
            DrawTextW(dc, buf, -1, &rFc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        } else {
            SelectObject(dc, smF); SetTextColor(dc, RGB(175, 226, 248));
            RECT rLbl = { 16, 76, 114, 102 };
            DrawTextW(dc, Tr(L"\x0411\x0420\x041E\x041D\x042F:", L"ARMOR:"), -1, &rLbl, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            const int cnt = std::min<int>(5, std::max<int>(1, st.armorPlateCount ? st.armorPlateCount : 5));
            for (int p = 0; p < cnt; ++p) {
                bool ok = (st.armorIntactMask & (1u << p)) != 0;
                int x0 = 116 + p * 42;
                fillR(x0, 78, x0 + 36, 100, ok ? RGB(52, 185, 238) : RGB(48, 20, 22));
                SetTextColor(dc, ok ? RGB(10, 22, 32) : RGB(220, 76, 76));
                swprintf_s(buf, ok ? L"%d" : L"X", p + 1);
                RECT rp = { x0, 78, x0 + 36, 100 };
                DrawTextW(dc, buf, -1, &rp, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
            if (st.tankLockRemSec > 0.05f) {
                fillR(336, 76, (int)W - 16, 102, (now & 256) ? RGB(175, 32, 32) : RGB(115, 22, 22));
                SetTextColor(dc, RGB(255, 240, 220));
                swprintf_s(buf, Tr(L"\x0422\x0410\x041D\x041A \x0411\x041B\x041E\x041A %.0fs", L"TANK LOCKED %.0fs"), st.tankLockRemSec);
                RECT rLk = { 338, 76, (int)W - 18, 102 };
                DrawTextW(dc, buf, -1, &rLk, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            } else if (st.flags & (kVrBossLaserCharge | kVrBossLaserFire)) {
                bool firing = (st.flags & kVrBossLaserFire) != 0;
                fillR(336, 76, (int)W - 16, 102, firing ? RGB(230, 50, 40) : RGB(215, 145, 30));
                SetTextColor(dc, RGB(255, 250, 235));
                RECT rLz = { 338, 76, (int)W - 18, 102 };
                DrawTextW(dc, firing ? Tr(L"\x041B\x0410\x0417\x0415\x0420 \x041E\x0413\x041E\x041D\x042C!", L"LASER FIRING!") : Tr(L"\x0417\x0410\x0420\x042F\x0414 \x041B\x0410\x0417\x0415\x0420\x0410", L"LASER CHARGING"), -1, &rLz, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            } else {
                fillR(336, 76, (int)W - 16, 102, RGB(22, 38, 56));
                SetTextColor(dc, RGB(170, 232, 252));
                RECT rRm = { 338, 76, (int)W - 18, 102 };
                DrawTextW(dc, Tr(L"\x0424\x041E\x0420\x041C\x0410: \x0420\x041E\x0411\x041E\x0422", L"FORM: ROBOT"), -1, &rRm, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
        }

        // Bottom row (y = 112..144): Native Destroyer kit & VR Grab status
        auto drawCd = [&](int x0, int x1, const wchar_t* name, float cd, COLORREF readyCol) {
            bool rdy = cd <= 0.05f;
            fillR(x0, 112, x1, 144, rdy ? RGB(20, 44, 52) : RGB(24, 24, 32));
            SelectObject(dc, smF);
            SetTextColor(dc, rdy ? readyCol : RGB(155, 165, 178));
            if (rdy) swprintf_s(buf, L"%ls: OK", name);
            else swprintf_s(buf, L"%ls: %.1fs", name, cd);
            RECT r = { x0 + 4, 112, x1 - 4, 144 };
            DrawTextW(dc, buf, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        };
        if (inTank) {
            float ab0Cd = 0, ab0Max = 12, ab1Cd = 0, ab1Max = 14, mgRem = 0, mgMax = 5.0f;
            bool mgAct = false;
            BossModeGetAbilityHud(ab0Cd, ab0Max, ab1Cd, ab1Max, mgAct, mgRem, mgMax);
            if (mgAct) {
                fillR(16, 112, 198, 144, RGB(96, 56, 12));
                SelectObject(dc, smF); SetTextColor(dc, RGB(255, 224, 96));
                swprintf_s(buf, Tr(L"[B] \x041F\x0423\x041B\x0415\x041C\x0401\x0422: %.1fs!", L"[B] COAX MG: %.1fs!"), mgRem);
                RECT rM = { 18, 112, 196, 144 };
                DrawTextW(dc, buf, -1, &rM, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            } else {
                drawCd(16, 198, Tr(L"[B] \x041F\x0423\x041B\x0415\x041C\x0401\x0422", L"[B] COAX MG"), ab1Cd, RGB(96, 225, 255));
            }
            drawCd(204, 366, Tr(L"[R3] \x0423\x0414\x0410\x0420", L"[R3] SEISMIC"), ab0Cd, RGB(255, 198, 86));
            fillR(372, 112, (int)W - 16, 144, RGB(20, 44, 52));
            SelectObject(dc, smF); SetTextColor(dc, RGB(125, 245, 175));
            RECT rXf = { 374, 112, (int)W - 18, 144 };
            DrawTextW(dc, Tr(L"[LS] \x0420\x041E\x0411\x041E\x0422", L"[LS] ROBOT"), -1, &rXf, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        } else {
            float ab0Cd = 0, ab0Max = 12, ab1Cd = 0, ab1Max = 16, barRem = 0, barMax = 3.5f;
            bool barAct = false;
            BossModeGetAbilityHud(ab0Cd, ab0Max, ab1Cd, ab1Max, barAct, barRem, barMax);
            if (barAct) {
                fillR(16, 112, 198, 144, RGB(96, 56, 12));
                SelectObject(dc, smF); SetTextColor(dc, RGB(255, 224, 96));
                swprintf_s(buf, Tr(L"[B] \x0417\x0410\x041B\x041F: %.1fs!", L"[B] BARRAGE: %.1fs!"), barRem);
                RECT rB = { 18, 112, 196, 144 };
                DrawTextW(dc, buf, -1, &rB, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            } else {
                drawCd(16, 198, Tr(L"[B] \x0417\x0410\x041B\x041F", L"[B] BARRAGE"), ab1Cd, RGB(96, 225, 255));
            }
            drawCd(204, 366, Tr(L"[R3] \x0412\x041E\x041B\x041D\x0410", L"[R3] SLAM"), ab0Cd, RGB(255, 198, 86));
            if (st.tankLockRemSec > 0.05f) {
                fillR(372, 112, (int)W - 16, 144, RGB(92, 22, 22));
                SelectObject(dc, smF); SetTextColor(dc, RGB(255, 160, 140));
                swprintf_s(buf, Tr(L"\x0411\x041B\x041E\x041A: %.0fs", L"LOCK: %.0fs"), st.tankLockRemSec);
                RECT rL = { 374, 112, (int)W - 18, 144 };
                DrawTextW(dc, buf, -1, &rL, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            } else {
                drawCd(372, (int)W - 16, Tr(L"\x0425\x0412\x0410\x0422", L"GRAB"), st.cdGrab, RGB(255, 212, 110));
            }
        }
    }

    if (showQte) {
        fillR(12, 74, (int)W - 12, 148, (now & 128) ? RGB(95, 18, 24) : RGB(65, 12, 18));
        SelectObject(dc, midF);
        SetTextColor(dc, RGB(255, 244, 175));
        const wchar_t* qteTxt = VRIsRunningOrFake()
            ? (qteWant < 0
                ? Tr(L"\x0412\x042B\x0420\x0412\x0410\x0422\x042C\x0421\x042F: [\u25C4 \x0421\x0422\x0418\x041A]  \u25BA", L"BREAK FREE: [\u25C4 STICK]  \u25BA")
                : Tr(L"\x0412\x042B\x0420\x0412\x0410\x0422\x042C\x0421\x042F: \u25C4  [\x0421\x0422\x0418\x041A \u25BA]", L"BREAK FREE: \u25C4  [STICK \u25BA]"))
            : (qteWant < 0
                ? Tr(L"\x0412\x042B\x0420\x0412\x0410\x0422\x042C\x0421\x042F: \x0416\x041C\x0418 [\u25C4 A]   D \u25BA", L"BREAK FREE: MASH [\u25C4 A]   D \u25BA")
                : Tr(L"\x0412\x042B\x0420\x0412\x0410\x0422\x042C\x0421\x042F: \x0416\x041C\x0418 \u25C4 A   [D \u25BA]", L"BREAK FREE: MASH \u25C4 A   [D \u25BA]"));
        RECT rQt = { 16, 78, (int)W - 16, 108 };
        DrawTextW(dc, qteTxt, -1, &rQt, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        const int bx0 = 28, bx1 = (int)W - 28, by0 = 114, by1 = 138;
        fillR(bx0, by0, bx1, by1, RGB(20, 26, 36));
        int fillW = (int)((float)(bx1 - bx0 - 4) * std::min(1.0f, std::max(0.0f, qteProg)));
        if (fillW > 0) fillR(bx0 + 2, by0 + 2, bx0 + 2 + fillW, by1 - 2, RGB(64, 224, 255));
    }

    GdiFlush();
    const uint32_t* src = (const uint32_t*)bits;
    px.assign((size_t)W * H, 0);
    const float a = 0.92f;
    for (UINT yy = 0; yy < H; ++yy) {
        for (UINT xx = 0; xx < W; ++xx) {
            uint32_t v = src[yy * W + xx];
            if ((v & 0x00FFFFFF) == 0) continue;
            uint32_t bC = (uint32_t)((v & 0xFF) * a);
            uint32_t gC = (uint32_t)(((v >> 8) & 0xFF) * a);
            uint32_t rC = (uint32_t)(((v >> 16) & 0xFF) * a);
            px[(size_t)yy * W + xx] = (rgba ? (rC | (gC << 8) | (bC << 16)) : (bC | (gC << 8) | (rC << 16))) | ((uint32_t)(255 * a) << 24);
        }
    }

    SelectObject(dc, oldFont);
    DeleteObject(hdrF); DeleteObject(midF); DeleteObject(smF);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
}

void RenderBossHudPixelsFwd(std::vector<uint32_t>& px, UINT W, UINT H, const VrNetBossPkt& st, bool isBoss, bool rgba)
{
    RenderBossHudPixels(px, W, H, st, isBoss, rgba);
}

static bool BuildBossHud(XrCompositionLayerQuad& q)
{
    VrNetBossPkt st;
    bool isBoss = false;
    if (!g_bossHud.sc || !BossModeGetHudState(st, isBoss)) return false;
    static std::vector<uint32_t> px;
    bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    RenderBossHudPixels(px, kBossHudW, kBossHudH, st, isBoss, rgba);
    if (px.empty()) return false;
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrAcquireSwapchainImage(g_bossHud.sc, &ai, &idx))) return false;
    xrWaitSwapchainImage(g_bossHud.sc, &wi);
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    imm->UpdateSubresource(g_bossHud.images[idx].texture, 0, nullptr, px.data(), kBossHudW * 4, 0);
    imm->Release();
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(g_bossHud.sc, &ri);

    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.viewSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_bossHud.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)kBossHudW, (int32_t)kBossHudH } };
    q.pose = { { -0.04f, 0.0f, 0.0f, 1.0f }, { 0.0f, 0.34f, -1.35f } };
    q.size = { 0.68f, 0.21f };
    return true;
}

// ---------------------------------------------------------------------------------------------
// Aim reticle: a small ring drawn by the compositor along the right controller's aim ray. The game's own
// crosshair sits at the centre of the view, which is wrong once the weapon follows the hand.
static Chain g_reticle;

static bool CreateReticle()
{
    const UINT S = 64;
    if (!CreateChain(g_reticle, S, S)) return false;
    std::vector<uint32_t> px(S * S);
    for (UINT y = 0; y < S; y++)
        for (UINT x = 0; x < S; x++) {
            float dx = x + 0.5f - S / 2.0f, dy = y + 0.5f - S / 2.0f, r = sqrtf(dx * dx + dy * dy);
            // white ring (r 18..24) with a dark outline, plus a centre dot; premultiplied alpha
            float white = (r > 18.5f && r < 23.5f) || r < 3.0f ? 1.0f : 0.0f;
            float dark = !white && ((r > 16.5f && r < 25.5f) || r < 4.5f) ? 0.8f : 0.0f;
            uint32_t a = (uint32_t)(255 * (white ? 1.0f : dark));
            uint32_t c = (uint32_t)(255 * white);
            px[y * S + x] = c | (c << 8) | (c << 16) | (a << 24);
        }
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    for (auto& img : g_reticle.images) imm->UpdateSubresource(img.texture, 0, nullptr, px.data(), S * 4, 0);
    imm->Release();
    // Cycle every image once so the runtime has released content to show.
    for (size_t i = 0; i < g_reticle.images.size(); i++) {
        uint32_t idx;
        XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
        XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
        wi.timeout = XR_INFINITE_DURATION;
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        if (XR_SUCCEEDED(xrAcquireSwapchainImage(g_reticle.sc, &ai, &idx))) {
            xrWaitSwapchainImage(g_reticle.sc, &wi);
            xrReleaseSwapchainImage(g_reticle.sc, &ri);
        }
    }
    return true;
}

// The game's own crosshair (it differs per weapon and turns red over an enemy): the middle of the HUD's crosshair
// layer - drawn there for the view centre - shown on the VR reticle instead of the ring (ReticleStyle=1).
static Chain g_reticleGame;
static DWORD g_reticleGameAt;

static const float kReticleCut = 0.6f;   // the game's crosshair: this part of the HUD's width around the centre (its
                                          // marks spread wide too - jumping and firing up to ~0.33 of it)

static void UpdateGameReticle(ID3D11ShaderResourceView* hud)
{
    if (!hud || g_cfg.reticleStyle != 1) return;
    const UINT S = IsLowVirtualMemory() ? 512 : 768;   // (~0.7 of the HUD's pixels: its thin lines stay)
    if (!g_reticleGame.sc && !CreateChain(g_reticleGame, S, S)) return;
    ID3D11Resource* r = nullptr;
    hud->GetResource(&r);
    D3D11_TEXTURE2D_DESC d = {};
    if (r) { ((ID3D11Texture2D*)r)->GetDesc(&d); r->Release(); }
    if (!d.Width || !d.Height) return;
    float half = kReticleCut * 0.5f, rect[4] = { 0.5f - half, 0.5f - half * d.Width / d.Height, 2 * half, 2 * half * d.Width / d.Height };
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrAcquireSwapchainImage(g_reticleGame.sc, &ai, &idx))) return;
    xrWaitSwapchainImage(g_reticleGame.sc, &wi);
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    float clear[4] = {};
    imm->ClearRenderTargetView(g_reticleGame.rtvs[idx], clear);
    xr.blit.Draw(xr.device, imm, hud, g_reticleGame.rtvs[idx], S, S, xr.linearize, true, rect, false, true);
    imm->Release();
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(g_reticleGame.sc, &ri);
    g_reticleGameAt = GetTickCount();
}

bool VRTurretAim(float q[4], float p[3])
{
    if (!g_tg.on || !g_tg.aimed) return false;
    XrQuaternionf o = YawPitchQuat(g_tg.yaw, g_tg.pitch);
    XrVector3f c = Rotate(o, { 0.0f, kTurretGrip[0].y, kTurretGrip[0].z });
    q[0] = o.x; q[1] = o.y; q[2] = o.z; q[3] = o.w;
    p[0] = c.x; p[1] = c.y; p[2] = c.z;
    return true;
}

// The ray shots travel along (LOCAL space, forward = -Z of the pose): the gun hand's aim as the gun is held (with
// both hands: onto the front hand, a virtual stock; smoothed - GunPose), a turret's aim, or the gaze in vehicles.
static XrQuaternionf QuatFromNegZDir(const float dl[3])
{
    float zx = -dl[0], zy = -dl[1], zz = -dl[2];
    float ux = 0.0f, uy = fabsf(dl[1]) > 0.98f ? 0.0f : 1.0f, uz = fabsf(dl[1]) > 0.98f ? 1.0f : 0.0f;
    float xx = uy * zz - uz * zy, xy = uz * zx - ux * zz, xz = ux * zy - uy * zx;
    float xl = sqrtf(xx * xx + xy * xy + xz * xz);
    if (xl < 1e-5f) return { 0, 0, 0, 1 };
    xx /= xl; xy /= xl; xz /= xl;
    float yx = zy * xz - zz * xy, yy = zz * xx - zx * xz, yz = zx * xy - zy * xx;
    float m00 = xx, m10 = xy, m20 = xz;
    float m01 = yx, m11 = yy, m21 = yz;
    float m02 = zx, m12 = zy, m22 = zz;
    float tr = m00 + m11 + m22;
    XrQuaternionf q = { 0, 0, 0, 1 };
    if (tr > 0.0f) {
        float s = sqrtf(tr + 1.0f) * 2.0f;
        q = { (m21 - m12) / s, (m02 - m20) / s, (m10 - m01) / s, 0.25f * s };
    } else if (m00 > m11 && m00 > m22) {
        float s = sqrtf(1.0f + m00 - m11 - m22) * 2.0f;
        q = { 0.25f * s, (m01 + m10) / s, (m02 + m20) / s, (m21 - m12) / s };
    } else if (m11 > m22) {
        float s = sqrtf(1.0f + m11 - m00 - m22) * 2.0f;
        q = { (m01 + m10) / s, 0.25f * s, (m12 + m21) / s, (m02 - m20) / s };
    } else {
        float s = sqrtf(1.0f + m22 - m00 - m11) * 2.0f;
        q = { (m02 + m20) / s, (m12 + m21) / s, 0.25f * s, (m10 - m01) / s };
    }
    return q;
}

static bool AimRay(XrTime t, XrPosef& hand)
{
    // a mounted turret: as its handrails aim it (as camera.cpp does)
    float q[4], p[3];
    if (WeaponsOnTurret() && !IKPawnIsVehicle() && VRTurretAim(q, p)) {
        hand.orientation = { q[0], q[1], q[2], q[3] };
        hand.position = { p[0], p[1], p[2] };
        return true;
    }
    // vehicles aim with the head only when right-hand aiming is disabled
    if (CameraVehicleAim() && xr.viewSpace) { if (!LocateHand(xr.viewSpace, t, hand)) return false; }
    else {
        XrVector3f grip;
        if (!LocateRightAim(t, hand, &grip)) return false;
        if (!IKPawnIsVehicle()) GunPoseApply(hand, grip);
        if (IKIsDestroyer()) {
            float yawRad = 0.0f, pitchRad = 0.0f;
            bool hasSlew = IKPawnIsVehicle()
                ? CameraGetDestroyerTankTurret(yawRad, pitchRad)
                : (VRGunHand() >= 0 && CameraGetDestroyerSlewAim(yawRad, pitchRad));
            if (hasSlew) {
                float dw[3] = { cosf(pitchRad) * cosf(yawRad), cosf(pitchRad) * sinf(yawRad), sinf(pitchRad) };
                float dl[3] = {};
                if (CameraWorldDirToVR(dw, dl)) hand.orientation = QuatFromNegZDir(dl);
            }
        }
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// 3D Holographic Cybertronian Gyro-Compass Sphere over the physical left hand during vehicle left-hand steering:
// - Quad 0: billboarded Fresnel holo-sphere shell
// - Quads 1-2: dual counter-rotating segmented gyro gimbal rings
// - Quads 3-4: crossed 3D glowing double-chevron vector pointer pointing dead along left-hand aim -Z
static bool UploadSquareChain(Chain& c, UINT s, const std::vector<uint32_t>& px)
{
    if (!c.sc || !xr.device || px.size() != (size_t)s * s) return false;
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    for (auto& img : c.images) imm->UpdateSubresource(img.texture, 0, nullptr, px.data(), s * 4, 0);
    imm->Release();
    for (size_t i = 0; i < c.images.size(); ++i) {
        uint32_t idx = 0;
        XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
        XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
        wi.timeout = XR_INFINITE_DURATION;
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        if (XR_SUCCEEDED(xrAcquireSwapchainImage(c.sc, &ai, &idx))) {
            xrWaitSwapchainImage(c.sc, &wi);
            xrReleaseSwapchainImage(c.sc, &ri);
        }
    }
    return true;
}

static int BuildBoostArrow(const XrPosef& head, XrTime time, XrCompositionLayerQuad (&marks)[6])
{
    if (!VRVehicleLeftSteerActive() || !IKPawnIsVehicle() || IKVehicleIsTank() ||
        !CameraPlayerView() || g_setup.active || g_wheel.open) return 0;
    const int hand = 0;   // physical left controller sets vehicle travel direction
    XrPosef aim;
    if (!time || !xr.aimSpace[hand] || !LocateHand(xr.aimSpace[hand], time, aim)) return 0;

    static Chain chOrb, chRing, chArrow;
    static bool ready = false;
    const UINT S_ORB = 256, S_RING = 256, S_ARR = 192;
    if (!ready) {
        if ((!chOrb.sc   && !CreateChain(chOrb,   S_ORB,  S_ORB))  ||
            (!chRing.sc  && !CreateChain(chRing,  S_RING, S_RING)) ||
            (!chArrow.sc && !CreateChain(chArrow, S_ARR,  S_ARR))) return 0;
        const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        auto pack = [rgba](float r, float g, float b, float a) -> uint32_t {
            a = fminf(fmaxf(a, 0.0f), 1.0f);
            auto cl = [](float v) -> uint32_t { return v <= 0.0f ? 0u : v >= 255.0f ? 255u : (uint32_t)v; };
            uint32_t R = cl(r * a), G = cl(g * a), B = cl(b * a), A = cl(255.0f * a);
            return (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | (A << 24);
        };

        // 1. Translucent Fresnel Holographic Orb shell
        {
            std::vector<uint32_t> px(S_ORB * S_ORB, 0);
            for (UINT y = 0; y < S_ORB; ++y) {
                float ny = ((y + 0.5f) / S_ORB) * 2.0f - 1.0f;
                float scan = (y & 3) ? 0.92f : 1.0f;
                for (UINT x = 0; x < S_ORB; ++x) {
                    float nx = ((x + 0.5f) / S_ORB) * 2.0f - 1.0f;
                    float r = hypotf(nx, ny);
                    if (r > 0.98f) continue;
                    float rr = r / 0.88f;
                    float a = 0.0f, cr = 24.0f, cg = 200.0f, cb = 255.0f;
                    if (rr <= 1.0f) {
                        float z = sqrtf(fmaxf(1.0f - rr * rr, 0.0f));
                        float fres = powf(1.0f - z, 2.6f);
                        float rim = expf(-powf((rr - 0.965f) / 0.032f, 2.0f));
                        float lat = fabsf(sinf(asinf(fminf(fmaxf(ny / 0.88f, -1.0f), 1.0f)) * 4.0f));
                        float grid = expf(-lat * 18.0f) * 0.14f * (1.0f - z * 0.55f);
                        a = (0.045f + fres * 0.34f + rim * 0.55f + grid) * scan;
                        cr = 26.0f + rim * 165.0f;
                        cg = 195.0f + rim * 55.0f;
                        cb = 255.0f;
                    } else {
                        a = expf(-(rr - 1.0f) * 14.0f) * 0.38f;
                        cr = 32.0f; cg = 210.0f; cb = 255.0f;
                    }
                    if (a > 0.008f) px[y * S_ORB + x] = pack(cr, cg, cb, a);
                }
            }
            if (!UploadSquareChain(chOrb, S_ORB, px)) return 0;
        }

        // 2. Segmented Cybertronian Gyro Compass Ring
        {
            std::vector<uint32_t> px(S_RING * S_RING, 0);
            for (UINT y = 0; y < S_RING; ++y) {
                float ny = ((y + 0.5f) / S_RING) * 2.0f - 1.0f;
                for (UINT x = 0; x < S_RING; ++x) {
                    float nx = ((x + 0.5f) / S_RING) * 2.0f - 1.0f;
                    float r = hypotf(nx, ny);
                    if (r < 0.68f || r > 0.99f) continue;
                    float ang = atan2f(ny, nx);
                    float mainRing = expf(-powf((r - 0.86f) / 0.024f, 2.0f));
                    float innerTrack = expf(-powf((r - 0.78f) / 0.011f, 2.0f)) * 0.45f;
                    float tick12 = powf(fmaxf(0.0f, cosf(ang * 12.0f)), 16.0f);
                    float card4  = powf(fmaxf(0.0f, cosf(ang * 4.0f)), 32.0f);
                    float gap4   = 0.25f + 0.75f * (1.0f - powf(fmaxf(0.0f, cosf(ang * 4.0f + 0.7854f)), 10.0f));
                    float tickMask = (r > 0.78f && r < 0.93f) ? tick12 * 0.55f : 0.0f;
                    float cardMask = (r > 0.74f && r < 0.96f) ? card4 * 0.95f : 0.0f;
                    float a = fminf((mainRing * gap4 * 0.78f + innerTrack + tickMask + cardMask), 0.92f);
                    float amber = fminf(cardMask * 1.4f, 1.0f);
                    float cr = 45.0f * (1.0f - amber) + 255.0f * amber;
                    float cg = 220.0f * (1.0f - amber) + 168.0f * amber;
                    float cb = 255.0f * (1.0f - amber) + 42.0f  * amber;
                    if (a > 0.01f) px[y * S_RING + x] = pack(cr, cg, cb, a);
                }
            }
            if (!UploadSquareChain(chRing, S_RING, px)) return 0;
        }

        // 3. Sleek glowing 3D double-chevron vector needle
        {
            std::vector<uint32_t> px(S_ARR * S_ARR, 0);
            for (UINT y = 0; y < S_ARR; ++y) {
                float along = (y + 0.5f) / S_ARR;
                for (UINT x = 0; x < S_ARR; ++x) {
                    float across = fabsf(((x + 0.5f) / S_ARR) * 2.0f - 1.0f);
                    float a = 0.0f, core = 0.0f, amber = 0.0f;
                    if (along >= 0.04f && along <= 0.48f) {
                        float t = (along - 0.04f) / 0.40f;
                        float outerW = t * 0.82f;
                        float innerW = fmaxf(0.0f, (t - 0.34f) * 0.72f);
                        float dHead = fmaxf(across - outerW, innerW - across);
                        float hGlow = expf(-fmaxf(dHead, 0.0f) * 22.0f) * (dHead < 0.0f ? 0.92f : 0.40f);
                        float hCore = dHead < -0.025f ? 1.0f : 0.0f;
                        a = fmaxf(a, hGlow);
                        core = fmaxf(core, hCore * (1.0f - t * 0.4f));
                        amber = fmaxf(amber, (1.0f - t) * 0.85f);
                    }
                    if (along >= 0.14f && along <= 0.90f) {
                        float fade = fminf((along - 0.14f) * 6.0f, (0.90f - along) * 4.5f);
                        float sp = expf(-powf(across / 0.085f, 2.0f)) * fminf(fmaxf(fade, 0.0f), 1.0f);
                        a = fmaxf(a, sp * 0.80f);
                        core = fmaxf(core, sp * 0.75f);
                    }
                    if (along >= 0.48f && along <= 0.82f) {
                        float t = (along - 0.48f) / 0.30f;
                        float outerW = t * 0.58f;
                        float innerW = fmaxf(0.0f, (t - 0.30f) * 0.52f);
                        float d2 = fmaxf(across - outerW, innerW - across);
                        float g2 = expf(-fmaxf(d2, 0.0f) * 20.0f) * (d2 < 0.0f ? 0.62f : 0.22f);
                        a = fmaxf(a, g2);
                    }
                    if (a > 0.01f) {
                        float cr = 40.0f + amber * 215.0f + core * 140.0f;
                        float cg = 218.0f - amber * 28.0f + core * 40.0f;
                        float cb = 255.0f - amber * 170.0f + core * 60.0f;
                        px[y * S_ARR + x] = pack(fminf(cr, 255.0f), fminf(cg, 255.0f), fminf(cb, 255.0f), a);
                    }
                }
            }
            if (!UploadSquareChain(chArrow, S_ARR, px)) return 0;
        }
        ready = true;
    }

    XrPosef grip = aim;
    if (xr.gripSpace[hand]) LocateHand(xr.gripSpace[hand], time, grip);
    XrVector3f pos = { grip.position.x, grip.position.y + 0.015f, grip.position.z };
    const float spinT = (float)(GetTickCount() & 0xFFFFF) * 0.001f;

    auto mkQuad = [&](XrCompositionLayerQuad& q, Chain& ch, UINT sz, XrQuaternionf ori, float w, float h) {
        q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        q.space = xr.localSpace;
        q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        q.subImage.swapchain = ch.sc;
        q.subImage.imageRect.extent = { (int32_t)sz, (int32_t)sz };
        q.pose.position = pos;
        q.pose.orientation = ori;
        q.size = { w, h };
    };

    XrVector3f toHead = { head.position.x - pos.x, head.position.y - pos.y, head.position.z - pos.z };
    float dhl = sqrtf(toHead.x * toHead.x + toHead.y * toHead.y + toHead.z * toHead.z);
    XrVector3f bN = dhl > 1e-3f ? XrVector3f{ toHead.x / dhl, toHead.y / dhl, toHead.z / dhl } : XrVector3f{ 0, 0, 1 };
    XrVector3f upRef = fabsf(bN.y) < 0.92f ? XrVector3f{ 0, 1, 0 } : XrVector3f{ 1, 0, 0 };
    XrVector3f bR = { upRef.y * bN.z - upRef.z * bN.y, upRef.z * bN.x - upRef.x * bN.z, upRef.x * bN.y - upRef.y * bN.x };
    float brl = sqrtf(bR.x * bR.x + bR.y * bR.y + bR.z * bR.z);
    bR = brl > 1e-3f ? XrVector3f{ bR.x / brl, bR.y / brl, bR.z / brl } : XrVector3f{ 1, 0, 0 };
    XrVector3f bU = { bN.y * bR.z - bN.z * bR.y, bN.z * bR.x - bN.x * bR.z, bN.x * bR.y - bN.y * bR.x };
    mkQuad(marks[0], chOrb, S_ORB, BasisToQuat(bR, bU, bN), 0.165f, 0.165f);

    XrQuaternionf qPitch90 = { -0.70710678f, 0, 0, 0.70710678f };
    float a1 = spinT * 1.25f;
    XrQuaternionf qSpin1 = { 0, 0, sinf(a1 * 0.5f), cosf(a1 * 0.5f) };
    mkQuad(marks[1], chRing, S_RING, QuatMul(aim.orientation, QuatMul(qPitch90, qSpin1)), 0.185f, 0.185f);

    float a2 = -spinT * 1.65f;
    XrQuaternionf qCant  = { sinf(0.33f), 0, 0, cosf(0.33f) };
    XrQuaternionf qRoll2 = { 0, sinf(0.45f), 0, cosf(0.45f) };
    XrQuaternionf qSpin2 = { 0, 0, sinf(a2 * 0.5f), cosf(a2 * 0.5f) };
    mkQuad(marks[2], chRing, S_RING, QuatMul(aim.orientation, QuatMul(qRoll2, QuatMul(qCant, qSpin2))), 0.175f, 0.175f);

    XrQuaternionf qArrH = QuatMul(aim.orientation, qPitch90);
    XrQuaternionf qArrV = QuatMul(aim.orientation, QuatMul(XrQuaternionf{ 0, 0, 0.70710678f, 0.70710678f }, qPitch90));
    mkQuad(marks[3], chArrow, S_ARR, qArrH, 0.088f, 0.195f);
    mkQuad(marks[4], chArrow, S_ARR, qArrV, 0.088f, 0.195f);
    return 5;
}

static bool BuildReticle(XrTime t, XrCompositionLayerQuad& q)
{
    bool turret = WeaponsOnTurret() && !IKPawnIsVehicle();   // (a turret has its ring always)
    if (!g_cfg.reticle || g_cfg.aimMode != 1 || (!turret && (VRGunHand() < 0 || WeaponsMeleeHeld() == VRGunHand()))) return false;   // no gun in hand
    if (!g_reticle.sc && !CreateReticle()) { g_cfg.reticle = 0; return false; }
    XrPosef hand;
    if (!AimRay(t, hand)) return false;
    // forward = -Z of the aim pose: always along the barrel
    const XrQuaternionf& o = hand.orientation;
    float fx = -2 * (o.x * o.z + o.y * o.w), fy = -2 * (o.y * o.z - o.x * o.w), fz = -(1 - 2 * (o.x * o.x + o.y * o.y));
    // on the game's own hit point when known (shots land exactly on the ring), else at ReticleDistance
    float d = g_cfg.reticleDistance;
    float hit = CameraAimHitMeters();
    if (hit > 0.0f) d = std::min(std::max(hit, 0.4f), 60.0f);
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    bool game = g_cfg.reticleStyle == 1 && g_reticleGame.sc && GetTickCount() - g_reticleGameAt < 300;
    const Chain& rc = game ? g_reticleGame : g_reticle;
    // the game's crosshair at its own angular size: the cut is kReticleCut of the view's width
    q.subImage.swapchain = rc.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)rc.width, (int32_t)rc.height } };
    q.pose.orientation = o;   // quad front (+Z) faces back along the ray, towards the player
    q.pose.position = { hand.position.x + fx * d, hand.position.y + fy * d, hand.position.z + fz * d };
    float size = d * 0.05f * g_cfg.reticleSize;   // ~3 degrees x ReticleSize
    q.size = { size, size };
    if (game) q.size.width = q.size.height = d * kReticleCut * 2.0f * g_eyeDone[0].renderTanH * g_cfg.reticleSize;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Sniper scope: with a sniper rifle brought up to the eye (or held two-handed) a round lens above the barrel
// shows the part of the right-eye image around where the shot lands, magnified. It is cut from the normal eye
// render (no extra rendering), so it is only as sharp as that region of the eye image.
static Chain g_scope;
static bool g_scopeHasImage;

static XrVector3f Rotate(const XrQuaternionf& q, XrVector3f v)   // q * v * conj(q)
{
    XrVector3f t = { 2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x) };
    return { v.x + q.w * t.x + (q.y * t.z - q.z * t.y), v.y + q.w * t.y + (q.z * t.x - q.x * t.z),
             v.z + q.w * t.z + (q.x * t.y - q.y * t.x) };
}

static bool ScopeWanted()
{
    return false;
}

// The lens' field of view: the game's zoom while it zooms, else ScopeFov.
static float ScopeFovDeg()
{
    float fov;
    if (CameraGameZoom(fov)) return std::min(std::max(fov, 3.0f), 40.0f);
    return g_cfg.scopeFov;
}

// Right-eye frame: cut the region around the hit point out of the eye image.
static void UpdateScope(ID3D11Texture2D* bb, const EyeFrame& f)
{
    g_scopeHasImage = false;
    XrPosef ray;
    if (!ScopeWanted() || !AimRay(f.time, ray)) return;
    XrVector3f fwd = Rotate(ray.orientation, { 0, 0, -1 });
    float hit = CameraAimHitMeters();
    float d = hit > 0.0f ? std::min(std::max(hit, 0.4f), 300.0f) : 50.0f;
    XrVector3f dir = { ray.position.x + fwd.x * d - f.pose.position.x, ray.position.y + fwd.y * d - f.pose.position.y,
                       ray.position.z + fwd.z * d - f.pose.position.z };
    const XrQuaternionf& o = f.pose.orientation;
    XrVector3f e = Rotate({ -o.x, -o.y, -o.z, o.w }, dir);   // into eye space (forward = -Z)
    if (e.z > -0.1f * sqrtf(e.x * e.x + e.y * e.y + e.z * e.z)) return;
    float tanR = f.renderTanH, tanU = f.renderTanV;
    float u = 0.5f + 0.5f * (e.x / -e.z) / tanR, v = 0.5f - 0.5f * (e.y / -e.z) / tanU;
    float s = tanf(ScopeFovDeg() * 0.5f * 0.0174533f);
    float rect[4] = { 0, 0, s / tanR, s / tanU };
    rect[0] = u - rect[2] * 0.5f;
    rect[1] = v - rect[3] * 0.5f;
    g_scopeHasImage = CopyToChain(g_scope, bb, rect, 512);
}

static bool BuildScope(XrTime t, XrCompositionLayerQuad& q)
{
    XrPosef ray;
    if (!g_scopeHasImage || !ScopeWanted() || !AimRay(t, ray)) return false;
    XrVector3f fwd = Rotate(ray.orientation, { 0, 0, -1 }), up = Rotate(ray.orientation, { 0, 1, 0 }),
               right = Rotate(ray.orientation, { 1, 0, 0 });
    float sc[4];
    ScopePlace(sc);
    float a = sc[2], b = sc[1], c = sc[0];
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_scope.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)g_scope.width, (int32_t)g_scope.height } };
    q.pose.orientation = ray.orientation;   // lens faces back along the barrel
    q.pose.position = { ray.position.x + fwd.x * a + up.x * b + right.x * c, ray.position.y + fwd.y * a + up.y * b + right.y * c,
                        ray.position.z + fwd.z * a + up.z * b + right.z * c };
    q.size = { sc[3], sc[3] };
    return true;
}

// ---------------------------------------------------------------------------------------------
// 360-degree Cubemap Face Capture (used by debug command `cubecap <dir>` to capture WFC's environment)
static std::mutex g_cubeCapMutex;
static std::string g_cubeCapPath;
static int g_cubeCapSkipFrames = 0;

void VRRequestCubemapFace(int faceIdx, const char* bmpPath)
{
    CameraSetCubemapFace(faceIdx);
    std::lock_guard<std::mutex> lock(g_cubeCapMutex);
    g_cubeCapPath = bmpPath ? bmpPath : "";
    g_cubeCapSkipFrames = 6;   // wait 6 frames so camera orientation & IK hide settle cleanly
}

static void SaveBackbufferBmp(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11Texture2D* bb, const char* path)
{
    if (!dev || !imm || !bb || !path || !*path) return;
    D3D11_TEXTURE2D_DESC bd = {};
    bb->GetDesc(&bd);
    if (!bd.Width || !bd.Height) return;
    ID3D11Texture2D* resolved = nullptr;
    ID3D11Texture2D* src = bb;
    DXGI_FORMAT fmt = ReadFormat(bd.Format);
    if (bd.SampleDesc.Count > 1) {
        D3D11_TEXTURE2D_DESC rd = bd;
        rd.SampleDesc = { 1, 0 };
        rd.BindFlags = 0; rd.MiscFlags = 0; rd.Format = fmt;
        if (SUCCEEDED(dev->CreateTexture2D(&rd, nullptr, &resolved)) && resolved) {
            imm->ResolveSubresource(resolved, 0, bb, 0, fmt);
            src = resolved;
        }
    }
    D3D11_TEXTURE2D_DESC sd = bd;
    sd.SampleDesc = { 1, 0 };
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0; sd.MiscFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.Format = fmt;
    ID3D11Texture2D* stage = nullptr;
    if (SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &stage)) && stage) {
        imm->CopyResource(stage, src);
        D3D11_MAPPED_SUBRESOURCE mr = {};
        if (SUCCEEDED(imm->Map(stage, 0, D3D11_MAP_READ, 0, &mr))) {
            const int W = (int)bd.Width, H = (int)bd.Height;
            const int rowBytes = ((W * 3 + 3) & ~3);
            std::vector<uint8_t> bmp((size_t)rowBytes * H, 0);
            const bool isBg = (fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                               fmt == DXGI_FORMAT_B8G8R8X8_UNORM || fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB);
            for (int y = 0; y < H; ++y) {
                const uint8_t* sp = (const uint8_t*)mr.pData + (size_t)y * mr.RowPitch;
                uint8_t* dp = bmp.data() + (size_t)y * rowBytes;
                for (int x = 0; x < W; ++x) {
                    if (isBg) { dp[x * 3 + 0] = sp[x * 4 + 0]; dp[x * 3 + 1] = sp[x * 4 + 1]; dp[x * 3 + 2] = sp[x * 4 + 2]; }
                    else      { dp[x * 3 + 0] = sp[x * 4 + 2]; dp[x * 3 + 1] = sp[x * 4 + 1]; dp[x * 3 + 2] = sp[x * 4 + 0]; }
                }
            }
            FILE* f = fopen(path, "wb");
            if (f) {
                uint32_t imgSz = (uint32_t)bmp.size();
                BITMAPFILEHEADER bfh = { 0x4D42, 54u + imgSz, 0, 0, 54u };
                BITMAPINFOHEADER bih = { sizeof(BITMAPINFOHEADER), W, -H, 1, 24, BI_RGB, imgSz, 0, 0, 0, 0 };
                fwrite(&bfh, sizeof(bfh), 1, f);
                fwrite(&bih, sizeof(bih), 1, f);
                fwrite(bmp.data(), imgSz, 1, f);
                fclose(f);
                Log("vr: cubemap face saved %s (%dx%d)", path, W, H);
            }
            imm->Unmap(stage, 0);
        }
        stage->Release();
    }
    SafeRelease(resolved);
}

static void SaveCubemapFaceIfPending(ID3D11Texture2D* bb)
{
    std::string path;
    {
        std::lock_guard<std::mutex> lock(g_cubeCapMutex);
        if (g_cubeCapPath.empty()) return;
        if (g_cubeCapSkipFrames > 0) { --g_cubeCapSkipFrames; return; }
        path = std::move(g_cubeCapPath);
        g_cubeCapPath.clear();
    }
    if (!bb || !xr.device) return;
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    if (imm) {
        SaveBackbufferBmp(xr.device, imm, bb, path.c_str());
        imm->Release();
    }
}

// ---------------------------------------------------------------------------------------------
// 360-degree Stereo VR Menu Room Projection Layer (renders behind the theater / menu screen)
static bool RenderMenuRoomProjection(ID3D11Texture2D* bb, XrTime displayTime, XrPosef& outHead,
                                     XrCompositionLayerProjectionView (&outViews)[2])
{
    if (!bb || !xr.device || !displayTime || g_cfg.menuRoomTheme < 0) return false;
    D3D11_TEXTURE2D_DESC bd = {};
    bb->GetDesc(&bd);
    if (!bd.Width || !bd.Height) return false;
    UINT rw = IsLowVirtualMemory() ? std::min<UINT>(bd.Width, 1024u) : bd.Width;
    UINT rh = IsLowVirtualMemory() ? std::min<UINT>(bd.Height, 1024u) : bd.Height;
    for (int e = 0; e < 2; ++e) {
        if (!g_eyes[e].sc || g_eyes[e].width != rw || g_eyes[e].height != rh)
            if (!CreateChain(g_eyes[e], rw, rh)) return false;
    }
    XrViewLocateInfo li = { XR_TYPE_VIEW_LOCATE_INFO };
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = displayTime;
    li.space = xr.localSpace;
    XrViewState vs = { XR_TYPE_VIEW_STATE };
    XrView views[2] = { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } };
    uint32_t n = 0;
    if (XR_FAILED(xrLocateViews(xr.session, &li, &vs, 2, &n, views)) || n != 2 ||
        !(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT))
        return false;
    outHead = views[0].pose;
    outHead.position.x = 0.5f * (views[0].pose.position.x + views[1].pose.position.x);
    outHead.position.y = 0.5f * (views[0].pose.position.y + views[1].pose.position.y);
    outHead.position.z = 0.5f * (views[0].pose.position.z + views[1].pose.position.z);

    const float floorY = -1.55f;
    MenuRoomHands hands = {};
    hands.activeHand = g_menuHand.load();
    hands.showEmitters = !CameraInGameplay();
    for (int h = 0; h < 2; ++h) {
        XrPosef aim = {};
        if (xr.aimSpace[h] && LocateHand(xr.aimSpace[h], displayTime, aim)) {
            hands.valid[h] = true;
            hands.pos[h][0] = aim.position.x; hands.pos[h][1] = aim.position.y; hands.pos[h][2] = aim.position.z;
            XrVector3f f = Rotate(aim.orientation, { 0.0f, 0.0f, -1.0f });
            hands.fwd[h][0] = f.x; hands.fwd[h][1] = f.y; hands.fwd[h][2] = f.z;
        }
    }

    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    const float timeSec = (float)(GetTickCount() & 0xFFFFF) * 0.001f;
    for (int e = 0; e < 2; ++e) {
        uint32_t idx = 0;
        XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
        XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
        wi.timeout = XR_INFINITE_DURATION;
        if (XR_FAILED(xrAcquireSwapchainImage(g_eyes[e].sc, &ai, &idx)) ||
            XR_FAILED(xrWaitSwapchainImage(g_eyes[e].sc, &wi))) {
            SafeRelease(imm);
            return false;
        }
        MenuRoomEye eye = {};
        eye.pos[0] = views[e].pose.position.x; eye.pos[1] = views[e].pose.position.y; eye.pos[2] = views[e].pose.position.z;
        eye.quat[0] = views[e].pose.orientation.x; eye.quat[1] = views[e].pose.orientation.y;
        eye.quat[2] = views[e].pose.orientation.z; eye.quat[3] = views[e].pose.orientation.w;
        eye.tanL = tanf(views[e].fov.angleLeft);
        eye.tanR = tanf(views[e].fov.angleRight);
        eye.tanU = tanf(views[e].fov.angleUp);
        eye.tanD = tanf(views[e].fov.angleDown);
        eye.rtv = g_eyes[e].rtvs[idx];
        eye.width = g_eyes[e].width;
        eye.height = g_eyes[e].height;
        MenuRoomRenderEye(xr.device, imm, eye, hands, g_cfg.menuRoomTheme, floorY, timeSec, xr.linearize);
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        xrReleaseSwapchainImage(g_eyes[e].sc, &ri);

        outViews[e] = { XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW };
        outViews[e].pose = views[e].pose;
        outViews[e].fov = views[e].fov;
        outViews[e].subImage.swapchain = g_eyes[e].sc;
        outViews[e].subImage.imageRect = { { 0, 0 }, { (int32_t)g_eyes[e].width, (int32_t)g_eyes[e].height } };
    }
    SafeRelease(imm);
    return true;
}

static void PresentServerBrowserOverlay(ID3D11Device* dev, ID3D11Texture2D* bb)
{
    if (!dev || !bb || !ServerBrowserIsOpen()) return;
    struct SbOverlay {
        ID3D11Device* dev = nullptr;
        Blitter blit;
        ID3D11Texture2D* tex = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        bool failed = false;
        void ReleaseAll() { SafeRelease(srv); SafeRelease(tex); blit.Reset(); dev = nullptr; }
    };
    static SbOverlay s_sb;
    if (s_sb.dev != dev) {
        s_sb.ReleaseAll();
        s_sb.dev = dev;
        s_sb.failed = !s_sb.blit.Init(dev);
        if (!s_sb.failed) {
            D3D11_TEXTURE2D_DESC td = { (UINT)kServerBrowserW, (UINT)kServerBrowserH, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 },
                                        D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
            if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &s_sb.tex)))
                dev->CreateShaderResourceView(s_sb.tex, nullptr, &s_sb.srv);
            if (!s_sb.srv) s_sb.failed = true;
        }
    }
    if (s_sb.failed) return;

    static std::vector<uint32_t> s_px;
    int bw = 0, bh = 0; bool changed = false;
    if (!ServerBrowserRenderPixels(s_px, bw, bh, changed) || s_px.empty()) return;

    D3D11_TEXTURE2D_DESC bd = {};
    bb->GetDesc(&bd);
    ID3D11RenderTargetView* rtv = nullptr;
    if (FAILED(dev->CreateRenderTargetView(bb, nullptr, &rtv)) || !rtv) return;
    ID3D11DeviceContext* imm = nullptr;
    dev->GetImmediateContext(&imm);
    if (changed) imm->UpdateSubresource(s_sb.tex, 0, nullptr, s_px.data(), (UINT)bw * 4, 0);
    float sbU0 = 0.0f, sbV0 = 0.0f, sbU1 = 1.0f, sbV1 = 1.0f;
    ServerBrowserViewportUV((int)bd.Width, (int)bd.Height, sbU0, sbV0, sbU1, sbV1);
    D3D11_VIEWPORT vp = {
        sbU0 * (float)bd.Width,
        sbV0 * (float)bd.Height,
        (sbU1 - sbU0) * (float)bd.Width,
        (sbV1 - sbV0) * (float)bd.Height,
        0.0f, 1.0f
    };
    s_sb.blit.Draw(dev, imm, s_sb.srv, rtv, bd.Width, bd.Height, false, true, nullptr, true, false, 1.0f, nullptr, &vp, false);
    imm->Release();
    rtv->Release();
}

static void PresentTheater(ID3D11Texture2D* bb)
{
    XrFrameState fs;
    if (!ConsumeOrWaitFrame(fs)) return;
    if (fs.predictedDisplayTime) UpdateStageFloor(fs.predictedDisplayTime);
    if (xr.device && bb && ServerBrowserIsOpen()) PresentServerBrowserOverlay(xr.device, bb);
    XrCompositionLayerQuad quad = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    XrCompositionLayerCylinderKHR cyl = { XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR };
    bool ok = fs.shouldRender && CopyToChain(g_theater, bb, nullptr, IsLowVirtualMemory() ? 1280u : 0u);
    XrPosef head = { { 0, 0, 0, 1 }, { 0, 0, 0 } };
    XrCompositionLayerProjectionView roomViews[2] = {};
    XrCompositionLayerProjection roomProj = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
    bool haveRoom = ok && RenderMenuRoomProjection(bb, fs.predictedDisplayTime, head, roomViews);
    if (haveRoom) {
        roomProj.space = xr.localSpace;
        roomProj.viewCount = 2;
        roomProj.views = roomViews;
    } else if (xr.viewSpace && fs.predictedDisplayTime) {
        LocateHand(xr.viewSpace, fs.predictedDisplayTime, head);
    }
    XrCompositionLayerQuad vrBtn[2], menuPtr[2], setPanel, setRay;
    int nBtn = 0, nPtr = 0;
    bool havePanel = false, haveRay = false;
    bool useCyl = false;
    const XrCompositionLayerBaseHeader* screenLayer = nullptr;
    if (ok) {
        float w = g_cfg.screenWidth;
        float h = w * (float)g_theater.height / (float)g_theater.width;
        quad.space = xr.localSpace;
        quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        quad.subImage.swapchain = g_theater.sc;
        quad.subImage.imageRect = { { 0, 0 }, { (int32_t)g_theater.width, (int32_t)g_theater.height } };
        quad.pose.orientation.w = 1.0f;
        quad.pose.position = { 0.0f, g_cfg.screenHeight, -g_cfg.screenDistance };
        quad.size = { w, h };
        g_lastTheaterQuad = quad;
        g_haveLastTheater = true;
        float angRad = g_cfg.menuCurveDeg * 0.0174532925f;
        useCyl = xr.hasCylinder && g_cfg.menuCurved != 0 && angRad > 0.05f;
        if (useCyl) {
            float centralAngle = std::min(std::max(angRad, 0.10f), 1.57f);
            float radius = w / centralAngle;
            cyl.space = xr.localSpace;
            cyl.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            cyl.subImage.swapchain = g_theater.sc;
            cyl.subImage.imageRect = quad.subImage.imageRect;
            cyl.pose.orientation = quad.pose.orientation;
            cyl.pose.position = { quad.pose.position.x, quad.pose.position.y, quad.pose.position.z + radius };
            cyl.radius = radius;
            cyl.centralAngle = centralAngle;
            cyl.aspectRatio = w / std::max(h, 0.01f);
            screenLayer = (const XrCompositionLayerBaseHeader*)&cyl;
        } else {
            screenLayer = (const XrCompositionLayerBaseHeader*)&quad;
        }
        nBtn = BuildMenuVRButton(head, quad, fs.predictedDisplayTime, vrBtn);
        bool suppressPtr = g_setup.active || g_menuVrBtnHover.load();
        nPtr = BuildMenuPointerLayers(head, quad, fs.predictedDisplayTime, suppressPtr, menuPtr);
        havePanel = BuildPanel(setPanel);
        haveRay = havePanel && BuildRay(head, setRay);
    } else {
        g_menuVrBtnHover = false;
        g_menuRayOnPanel = false;
        GfxMenuPointer(-1.0f, -1.0f, false, 0.0f, false);
    }
    XrResult r = XR_SUCCESS;
    if (ok && haveRoom) {
        r = EndFrame(fs, (XrCompositionLayerBaseHeader*)&roomProj,
                     { screenLayer,
                       nBtn > 0 ? (XrCompositionLayerBaseHeader*)&vrBtn[0] : nullptr,
                       nBtn > 1 ? (XrCompositionLayerBaseHeader*)&vrBtn[1] : nullptr,
                       nPtr > 0 ? (XrCompositionLayerBaseHeader*)&menuPtr[0] : nullptr,
                       nPtr > 1 ? (XrCompositionLayerBaseHeader*)&menuPtr[1] : nullptr,
                       havePanel ? (XrCompositionLayerBaseHeader*)&setPanel : nullptr,
                       haveRay ? (XrCompositionLayerBaseHeader*)&setRay : nullptr });
    } else {
        r = EndFrame(fs, ok ? screenLayer : nullptr,
                     { nBtn > 0 ? (XrCompositionLayerBaseHeader*)&vrBtn[0] : nullptr,
                       nBtn > 1 ? (XrCompositionLayerBaseHeader*)&vrBtn[1] : nullptr,
                       nPtr > 0 ? (XrCompositionLayerBaseHeader*)&menuPtr[0] : nullptr,
                       nPtr > 1 ? (XrCompositionLayerBaseHeader*)&menuPtr[1] : nullptr,
                       havePanel ? (XrCompositionLayerBaseHeader*)&setPanel : nullptr,
                       haveRay ? (XrCompositionLayerBaseHeader*)&setRay : nullptr });
    }
    if (XR_FAILED(r) && useCyl && xr.hasCylinder) {
        xr.hasCylinder = false;
        Log("vr: curved cylinder layer rejected (%d) -> falling back to flat quad", (int)r);
    }
}

static void PresentStereo(ID3D11Texture2D* bb, const EyeFrame& f)
{
    g_overlayPose = &f.pose;
    g_overlayEye = f.eye;
    g_overlayFov = f.fov;
    g_overlayHud = g_cfg.hudMarkersInEyes && CameraPlayerView() ? g_frameHud[kHudEyes] : nullptr;
    g_overlayHudScale = f.hudScale;
    EyeReproj reproj = {
        tanf(f.submitFov.angleLeft), tanf(f.submitFov.angleRight),
        tanf(f.submitFov.angleUp), tanf(f.submitFov.angleDown),
        cosf(f.roll), sinf(f.roll),
        1.0f / std::max(f.renderTanH, 0.01f), 1.0f / std::max(f.renderTanV, 0.01f),
        1.0f
    };
    bool copied = CopyToChain(g_eyes[f.eye], bb, nullptr, 0, &reproj);
    g_overlayPose = nullptr;
    g_overlayEye = -1;
    if (!copied) return;
    if (f.eye == 1) UpdateScope(bb, f);
    bool split = g_frameHud[kHudEyes] || g_frameHud[kHudPanel] || g_frameHud[kHudReticle] || g_frameHud[kHudSubtitles];
    if (split && f.eye == 1) {
        g_hudHasImage = (g_frameHud[kHudPanel] || g_frameHud[kHudSubtitles]) &&
                        CopyHud(g_frameHud[kHudPanel], g_frameHud[kHudSubtitles]);
        UpdateGameReticle(g_frameHud[kHudReticle]);
    }
    else if (!g_cfg.vrHud) g_hudHasImage = false;
    g_eyeDone[f.eye] = f;
    g_eyeHave[f.eye] = true;
    if (f.eye != 1 || !g_eyeHave[0]) return;   // submit after each left+right pair
    g_eyeHave[0] = g_eyeHave[1] = false;

    static bool stereoDiagLogged;
    if (!stereoDiagLogged) {
        stereoDiagLogged = true;
        Log("vr: stereo frustum: eye %ux%u aspect %.3f renderTan %.3fx%.3f; L fov [%.1f %.1f %.1f %.1f] R fov [%.1f %.1f %.1f %.1f]",
            g_eyes[0].width, g_eyes[0].height, g_aspect.load(), g_eyeDone[0].renderTanH, g_eyeDone[0].renderTanV,
            g_eyeDone[0].submitFov.angleLeft * 57.29578f, g_eyeDone[0].submitFov.angleRight * 57.29578f,
            g_eyeDone[0].submitFov.angleUp * 57.29578f, g_eyeDone[0].submitFov.angleDown * 57.29578f,
            g_eyeDone[1].submitFov.angleLeft * 57.29578f, g_eyeDone[1].submitFov.angleRight * 57.29578f,
            g_eyeDone[1].submitFov.angleUp * 57.29578f, g_eyeDone[1].submitFov.angleDown * 57.29578f);
    }

    XrFrameState fs;
    if (!ConsumeOrWaitFrame(fs)) return;
    XrCompositionLayerProjectionView pv[2] = { { XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW }, { XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW } };
    for (int i = 0; i < 2; i++) {
        pv[i].pose = g_eyeDone[i].submitPose;
        pv[i].fov = g_eyeDone[i].submitFov;
        pv[i].subImage.swapchain = g_eyes[i].sc;
        pv[i].subImage.imageRect = { { 0, 0 }, { (int32_t)g_eyes[i].width, (int32_t)g_eyes[i].height } };
        g_lastProjViews[i] = pv[i];
    }
    g_haveLastProj = true;
    XrCompositionLayerProjection proj = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
    proj.space = xr.localSpace;
    proj.viewCount = 2;
    proj.views = pv;
    XrCompositionLayerQuad reticle, hud;
    bool haveReticle = fs.shouldRender && BuildReticle(fs.predictedDisplayTime, reticle);
    // head pose for the HUD panel: between the two eyes, oriented like the left eye
    XrPosef head = g_eyeDone[0].pose;
    head.orientation = g_eyeDone[0].real;
    head.position = { (g_eyeDone[0].pose.position.x + g_eyeDone[1].pose.position.x) * 0.5f,
                      (g_eyeDone[0].pose.position.y + g_eyeDone[1].pose.position.y) * 0.5f,
                      (g_eyeDone[0].pose.position.z + g_eyeDone[1].pose.position.z) * 0.5f };
    bool haveHud = fs.shouldRender && g_cfg.vrHud && BuildHud(head, hud);
    XrCompositionLayerQuad scope, wheel, pullMark;
    bool haveScope = fs.shouldRender && BuildScope(fs.predictedDisplayTime, scope);
    bool havePullMark = fs.shouldRender && BuildPullMark(head, pullMark);
    XrCompositionLayerQuad grips[3];
    bool haveGrips = fs.shouldRender && BuildTurretGrips(head, grips);
    static bool scopeWas;
    if (haveScope != scopeWas) { Log("vr: scope %s", haveScope ? "shown" : "hidden"); scopeWas = haveScope; }
    bool haveWheel = fs.shouldRender && BuildWheel(wheel);
    XrCompositionLayerQuad wrist, promptBadge, tipBanner, dmgVig, boostMarks[6];
    bool haveWrist = fs.shouldRender && BuildWristDock(head, fs.predictedDisplayTime, wrist);
    g_haveLastWrist = haveWrist;
    if (haveWrist) g_lastWristQuad = wrist;
    bool havePromptBadge = fs.shouldRender && BuildPromptIconBadge(promptBadge);
    bool haveTipBanner = fs.shouldRender && !havePromptBadge && BuildControlHintBanner(tipBanner);
    bool haveDmgVig = fs.shouldRender && BuildDamageVignette(dmgVig);
    int nBoost = fs.shouldRender ? BuildBoostArrow(head, fs.predictedDisplayTime, boostMarks) : 0;
    XrCompositionLayerQuad panel, mark0, mark1, mark2;
    bool havePanel = fs.shouldRender && BuildPanel(panel);
    XrTime mt = fs.predictedDisplayTime;
    bool haveMark0 = havePanel && BuildZoneMark(0, mt, head, mark0), haveMark1 = havePanel && BuildZoneMark(1, mt, head, mark1);
    bool haveMark2 = havePanel && BuildZoneMark(2, mt, head, mark2);
    XrCompositionLayerQuad ray;
    bool haveRay = havePanel && BuildRay(head, ray);
    EndFrame(fs, fs.shouldRender ? (XrCompositionLayerBaseHeader*)&proj : nullptr,
             { haveGrips ? (XrCompositionLayerBaseHeader*)&grips[2] : nullptr,
               haveGrips ? (XrCompositionLayerBaseHeader*)&grips[0] : nullptr,
               haveGrips ? (XrCompositionLayerBaseHeader*)&grips[1] : nullptr,
               haveHud ? (XrCompositionLayerBaseHeader*)&hud : nullptr,
               havePromptBadge ? (XrCompositionLayerBaseHeader*)&promptBadge : nullptr,
               haveTipBanner ? (XrCompositionLayerBaseHeader*)&tipBanner : nullptr,
               havePullMark ? (XrCompositionLayerBaseHeader*)&pullMark : nullptr,
               haveScope ? (XrCompositionLayerBaseHeader*)&scope : nullptr,
               haveReticle && !haveWheel ? (XrCompositionLayerBaseHeader*)&reticle : nullptr,
               nBoost > 0 ? (XrCompositionLayerBaseHeader*)&boostMarks[0] : nullptr,
               nBoost > 1 ? (XrCompositionLayerBaseHeader*)&boostMarks[1] : nullptr,
               nBoost > 2 ? (XrCompositionLayerBaseHeader*)&boostMarks[2] : nullptr,
               nBoost > 3 ? (XrCompositionLayerBaseHeader*)&boostMarks[3] : nullptr,
               nBoost > 4 ? (XrCompositionLayerBaseHeader*)&boostMarks[4] : nullptr,
               haveWrist ? (XrCompositionLayerBaseHeader*)&wrist : nullptr,
               haveWheel ? (XrCompositionLayerBaseHeader*)&wheel : nullptr,
               haveDmgVig ? (XrCompositionLayerBaseHeader*)&dmgVig : nullptr,
               havePanel ? (XrCompositionLayerBaseHeader*)&panel : nullptr,
               haveMark0 ? (XrCompositionLayerBaseHeader*)&mark0 : nullptr,
               haveMark1 ? (XrCompositionLayerBaseHeader*)&mark1 : nullptr,
               haveMark2 ? (XrCompositionLayerBaseHeader*)&mark2 : nullptr,
               haveRay ? (XrCompositionLayerBaseHeader*)&ray : nullptr });
}

static void PresentFlatBossHud(IDXGISwapChain* sc, ID3D11Resource* gameBB)
{
    VrNetBossPkt st;
    bool isBoss = false;
    if (!BossModeGetHudState(st, isBoss)) return;

    struct FlatBossOverlay {
        ID3D11Device* dev = nullptr;
        Blitter blit;
        ID3D11Texture2D* hudTex = nullptr;
        ID3D11ShaderResourceView* hudSrv = nullptr;
        bool failed = false;
        void ReleaseAll() {
            SafeRelease(hudSrv); SafeRelease(hudTex);
            blit.Reset();
            dev = nullptr;
        }
    };
    static FlatBossOverlay s_flat;

    ID3D11Device* dev = nullptr;
    if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev)) || !dev) return;
    if (s_flat.dev != dev) {
        s_flat.ReleaseAll();
        s_flat.dev = dev;
        s_flat.failed = !s_flat.blit.Init(dev);
        if (!s_flat.failed) {
            D3D11_TEXTURE2D_DESC td = { kBossHudW, kBossHudH, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
            if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &s_flat.hudTex)))
                dev->CreateShaderResourceView(s_flat.hudTex, nullptr, &s_flat.hudSrv);
            if (!s_flat.hudSrv) s_flat.failed = true;
        }
    }
    if (s_flat.failed) { dev->Release(); return; }

    ID3D11Texture2D* bb = nullptr;
    if (gameBB) gameBB->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&bb);
    if (!bb && FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) { dev->Release(); return; }

    D3D11_TEXTURE2D_DESC bd = {};
    bb->GetDesc(&bd);
    ID3D11RenderTargetView* rtv = nullptr;
    if (FAILED(dev->CreateRenderTargetView(bb, nullptr, &rtv)) || !rtv) {
        bb->Release(); dev->Release(); return;
    }

    ID3D11DeviceContext* imm = nullptr;
    dev->GetImmediateContext(&imm);

    static std::vector<uint32_t> hudPx;
    RenderBossHudPixels(hudPx, kBossHudW, kBossHudH, st, isBoss, false);
    if (!hudPx.empty()) {
        imm->UpdateSubresource(s_flat.hudTex, 0, nullptr, hudPx.data(), kBossHudW * 4, 0);
        const float scale = (bd.Width >= 800) ? 1.0f : ((float)bd.Width / 800.0f);
        const float drawW = kBossHudW * scale, drawH = kBossHudH * scale;
        D3D11_VIEWPORT vp = { ((float)bd.Width - drawW) * 0.5f, 16.0f, drawW, drawH, 0.0f, 1.0f };
        s_flat.blit.Draw(dev, imm, s_flat.hudSrv, rtv, bd.Width, bd.Height, false, true, nullptr, true, false, 1.0f, nullptr, &vp, false);
    }

    imm->Release();
    rtv->Release();
    bb->Release();
    dev->Release();
}

// Called on the game's render/present thread for every presented frame (gameBB: the game's own picture of it,
// dgVoodoo's D3D9 backbuffer texture, or null).
static void VRFrame(IDXGISwapChain* sc, ID3D11Resource* gameBB)
{
    if (!g_cfg.vrEnabled) {
        if (!xr.failed) { xr.failed = true; Log("vr: flatscreen PC mode (VR disabled)"); }
        PresentFlatBossHud(sc, gameBB);
        if (ServerBrowserIsOpen()) {
            DXGI_SWAP_CHAIN_DESC sd = {};
            if (SUCCEEDED(sc->GetDesc(&sd)) && sd.OutputWindow) ServerBrowserFlatPoll(sd.OutputWindow);
            ID3D11Device* dev = nullptr;
            if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev)) && dev) {
                ID3D11Texture2D* bb = nullptr;
                if (gameBB) gameBB->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&bb);
                if (!bb) sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
                if (bb) { PresentServerBrowserOverlay(dev, bb); bb->Release(); }
                dev->Release();
            }
        }
        return;
    }
    if (xr.failed) return;
    if (!xr.session) {
        static DWORD nextTry;
        if (GetTickCount() < nextTry) return;
        ID3D11Device* dev = nullptr;
        if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev))) { xr.failed = true; Log("vr: swapchain has no D3D11 device"); return; }
        bool ok = InitXR(dev);
        dev->Release();
        if (!ok) {
            if (g_retryLater) nextTry = GetTickCount() + 3000;
            else { xr.failed = true; Log("vr: init failed, running flat"); }
            return;
        }
    }
    DWORD tid = GameThreadId();
    bool begunOnGameThread = g_xrFrameBegun && (!tid || GetCurrentThreadId() == tid);
    if (!begunOnGameThread) {
        PollEvents();
        if (!xr.running) { ResetStereo(); return; }
        if (!g_bossHud.sc && PickFormat() && CreateChain(g_bossHud, kBossHudW, kBossHudH)) {
            std::vector<uint32_t> clearPx((size_t)kBossHudW * kBossHudH, 0);
            ID3D11DeviceContext* imm = nullptr;
            xr.device->GetImmediateContext(&imm);
            for (auto& img : g_bossHud.images)
                imm->UpdateSubresource(img.texture, 0, nullptr, clearPx.data(), kBossHudW * 4, 0);
            imm->Release();
            for (size_t i = 0; i < g_bossHud.images.size(); ++i) {
                uint32_t idx = 0;
                XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
                XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
                wi.timeout = XR_INFINITE_DURATION;
                XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
                if (XR_SUCCEEDED(xrAcquireSwapchainImage(g_bossHud.sc, &ai, &idx))) {
                    xrWaitSwapchainImage(g_bossHud.sc, &wi);
                    xrReleaseSwapchainImage(g_bossHud.sc, &ri);
                }
            }
        }
        UpdateInput();
    } else if (!xr.running) {
        g_xrFrameBegun = false;
        ResetStereo();
        return;
    }

    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) return;
    D3D11_TEXTURE2D_DESC bd;
    bb->GetDesc(&bd);
    // The picture comes from the window's back buffer - unless the window is smaller than the game's picture: a render
    // size taller than the desktop (2560 on a 2560-high desktop) and dgVoodoo fits the window into it, the swapchain
    // with it (2560x2547), and copies only the top of the picture there. Then from the game's backbuffer texture, whole.
    ID3D11Texture2D* gt = nullptr;
    if (gameBB && SUCCEEDED(gameBB->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&gt))) {
        D3D11_TEXTURE2D_DESC gd;
        gt->GetDesc(&gd);
        bool use = (gd.Width != bd.Width || gd.Height != bd.Height);
        static bool used;
        if (use != used) {
            used = use;
            if (use) Log("vr: picture from the game's backbuffer %ux%u msaa %u (the window's swapchain is %ux%u)",
                         gd.Width, gd.Height, gd.SampleDesc.Count, bd.Width, bd.Height);
            else Log("vr: picture from the window's swapchain %ux%u", bd.Width, bd.Height);
        }
        if (use) { bb->Release(); bb = gt; bd = gd; gt = nullptr; }
        SafeRelease(gt);
    } else if (!gameBB && g_cfg.renderWidth > 0 && g_cfg.renderHeight > 0 &&
               (bd.Width != (UINT)g_cfg.renderWidth || bd.Height != (UINT)g_cfg.renderHeight)) {
        static bool warnedMiss;
        if (!warnedMiss) {
            warnedMiss = true;
            Log("vr: WARNING window swapchain %ux%u differs from RenderSize %dx%d and game backbuffer was not captured yet",
                bd.Width, bd.Height, g_cfg.renderWidth, g_cfg.renderHeight);
        }
    }
    g_aspect = (float)bd.Width / (float)bd.Height;
    SaveCubemapFaceIfPending(bb);

    EyeFrame f;
    bool have = false;
    size_t depth = 0;
    {
        std::lock_guard<std::mutex> lock(g_stereoMutex);
        depth = g_pending.size();
        if (GameSingleThreadRender()) {
            // this tick's eye(s), in order (pass 1 pops left eye, pass 2 pops right eye)
            g_pending.clear();
            if (g_tickEyeFrame == GameFrameCount() && g_tickEyeNext < g_tickEyeCount) {
                depth = (size_t)(g_tickEyeCount - g_tickEyeNext);
                f = g_tickEyes[g_tickEyeNext++];
                have = true;
                if (g_tickEyeNext >= g_tickEyeCount) g_tickEyeFrame = -1;
            } else {
                depth = 0;
            }
        } else if (!g_pending.empty()) { f = g_pending.front(); g_pending.pop_front(); have = true; }
    }
    if (g_cfg.logCameraSeq > 0) Log("seq: present (game frame %ld, %u eye frames waited)", GameFrameCount(), (unsigned)depth);
    {   // debug: how many eye frames wait when a frame is shown (a stale extra one = every frame in the wrong eye)
        static long hist[6];
        static DWORD at;
        hist[std::min<size_t>(depth, 5)]++;
        if (g_cfg.logFps && GetTickCount() - at > 5000) {
            at = GetTickCount();
            Log("vr: eye queue at present: 0:%ld 1:%ld 2:%ld 3:%ld 4:%ld", hist[0], hist[1], hist[2], hist[3], hist[4]);
            memset(hist, 0, sizeof(hist));
        }
    }
    bool stereo = g_cfg.vrMode == 1 && CameraInGameplay();
    if (stereo != g_wasStereo) {
        Log("vr: %s", stereo ? "stereo gameplay view" : "theater screen");
        if (stereo && IsLowVirtualMemory() && g_theater.sc) {
            DestroyChain(g_theater);
            g_haveLastTheater = false;
        }
        if (stereo) {
            LogMemory("3D view");
            g_menuVrBtnHover = false;
            g_menuRayOnPanel = false;
            GfxMenuPointer(-1.0f, -1.0f, false, 0.0f, false);
        }
        g_wasStereo = stereo;
        if (!stereo) { g_haveLastWrist = false; ResetStereo(); }   // (not when the 3D view starts: the frame in flight would be dropped and every
                                      // later frame would go to the wrong eye)
    }
    if (stereo) {
        static long pops, misses;
        if (have) {
            PresentStereo(bb, f);
            pops++;
        } else {
            misses++;
            if (begunOnGameThread && g_xrFrameBegun) {
                FinishUnsubmittedFrame(g_xrFrameState);
                g_xrFrameBegun = false;
            }
        }
        if (g_cfg.logFps && (pops + misses) % 600 == 0) Log("vr: stereo frames %ld, frames without eye data %ld", pops, misses);
    } else {
        PresentTheater(bb);
    }
    bb->Release();
}


// ---------------------------------------------------------------------------------------------
// Present hooks
typedef HRESULT(STDMETHODCALLTYPE* PFN_Present)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_Present1)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
static PFN_Present g_origPresent;
static PFN_Present1 g_origPresent1;
static std::atomic<long> g_frames;

void TraceInstall(ID3D11Device* dev);
void TraceEndFrame(ID3D11ShaderResourceView* layers[kHudLayers], ID3D11Resource** gameBB);
void HudSetWanted(bool on);

static void OnPresent(IDXGISwapChain* sc, UINT flags)
{
    if (flags & DXGI_PRESENT_TEST) return;
    GfxNextFrame();
    ID3D11Resource* gameBB = nullptr;
    if (g_cfg.vrEnabled) {
        // Always install D3D context trace so dgVoodoo's full-size D3D9 backbuffer is recovered even when
        // FloatingHud=0 (otherwise smaller monitors truncate the window swapchain and corrupt stereo FOV/aspect).
        ID3D11Device* dev = nullptr;
        if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev))) { TraceInstall(dev); dev->Release(); }
        TraceEndFrame(g_frameHud, &gameBB);
        // Split the HUD off the next frame while the 3D view is shown.
        HudSetWanted(g_cfg.vrHud && g_cfg.vrMode == 1 && xr.running && CameraInGameplay());
    }
    long n = ++g_frames;
    if (n == 1) {
        DXGI_SWAP_CHAIN_DESC d = {};
        sc->GetDesc(&d);
        wchar_t cls[64] = {};
        GetClassNameW(d.OutputWindow, cls, 64);
        RECT rc = {};
        GetClientRect(d.OutputWindow, &rc);
        Log("vr: first Present on swapchain %p: %ux%u windowed %d swapeffect %d window %p '%ls' client %ldx%ld", sc,
            d.BufferDesc.Width, d.BufferDesc.Height, d.Windowed, d.SwapEffect, d.OutputWindow, cls, rc.right, rc.bottom);
        LogMemory("first frame");
    }
    if (g_cfg.logFps) {
        static DWORD t0 = GetTickCount();
        static long n0 = 0;
        DWORD now = GetTickCount();
        if (now - t0 >= 5000) {
            Log("fps: %.1f", (n - n0) * 1000.0f / (now - t0));
            static int k;
            if (++k % 6 == 0) LogMemory("now");
            t0 = now;
            n0 = n;
        }
    }
    extern volatile bool g_d3dOwnCalls;
    g_d3dOwnCalls = true;
    static void* s_faultAt;
    __try {
        VRFrame(sc, gameBB);
    } __except (s_faultAt = (GetExceptionInformation())->ExceptionRecord->ExceptionAddress, EXCEPTION_EXECUTE_HANDLER) {
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&OnPresent, &self);
        Log("vr: exception %08X at %p (mod+%X) in VRFrame - VR disabled", GetExceptionCode(), s_faultAt,
            (unsigned)((uintptr_t)s_faultAt - (uintptr_t)self));
        xr.failed = true;
    }
    g_d3dOwnCalls = false;
}

static HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    OnPresent(sc, flags);
    extern int g_debugWindowEye;
    bool GameDrawingRightEye();
    if (g_debugWindowEye && xr.running && CameraInGameplay() && (GameDrawingRightEye() ? 2 : 1) != g_debugWindowEye)
        return S_OK;   // debug: this eye's drawing is not shown in the window
    return g_origPresent(sc, xr.running ? 0 : sync, flags);   // headset paces the game, not the monitor
}

static HRESULT STDMETHODCALLTYPE HookPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* pp)
{
    OnPresent(sc, flags);
    return g_origPresent1(sc, xr.running ? 0 : sync, flags, pp);
}

static LRESULT CALLBACK DummyProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

static bool InstallPresentHooks()
{
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DummyProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"TWFCVRDummy";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 1;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.Width = sd.BufferDesc.Height = 64;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* sc = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd,
                                               &sc, &dev, nullptr, &ctx);
    if (FAILED(hr)) { Log("vr: dummy swapchain failed %08X", hr); DestroyWindow(hwnd); return false; }
    void** vt = *(void***)sc;
    void* present = vt[8];
    void* present1 = nullptr;
    IDXGISwapChain1* sc1 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), (void**)&sc1))) {
        present1 = (*(void***)sc1)[22];
        sc1->Release();
    }
    sc->Release(); ctx->Release(); dev->Release();
    DestroyWindow(hwnd);

    MH_Initialize();
    bool ok = MH_CreateHook(present, (void*)HookPresent, (void**)&g_origPresent) == MH_OK;
    if (present1 && MH_CreateHook(present1, (void*)HookPresent1, (void**)&g_origPresent1) != MH_OK) present1 = nullptr;
    MH_EnableHook(MH_ALL_HOOKS);
    Log("vr: Present hook %s (%p), Present1 hook %s (%p)", ok ? "ok" : "FAILED", present, present1 ? "ok" : "none", present1);
    return ok;
}

static DWORD WINAPI VRThread(LPVOID)
{
    // dgVoodoo loads d3d11 when the game creates its D3D9 device; hooking earlier is fine too, but the
    // dummy device must not be created under the loader lock, hence this thread.
    InstallPresentHooks();
    return 0;
}

void VRStart()
{
    if (g_cfg.renderWidth > 0 && g_cfg.renderHeight > 0)
        g_aspect = (float)g_cfg.renderWidth / (float)g_cfg.renderHeight;
    CloseHandle(CreateThread(nullptr, 0, VRThread, nullptr, 0, nullptr));
}
