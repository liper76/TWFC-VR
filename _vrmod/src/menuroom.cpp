// D3D11 stereo VR environment renderer for TWFC menus & loading screens.
// Renders an authentic 360-degree WFC Cybertron cubemap with a true 6-DoF Cybertronian octagonal floor podium
// and minimalist holographic controller emitters onto OpenXR eye targets via deferred D3D11 command lists
// (leaving dgVoodoo's immediate context untouched).
#include "common.h"
#include "menuroom.h"
#include <d3dcompiler.h>
#include <wincodec.h>
#include <objbase.h>
#include <math.h>
#include <stdio.h>
#include <algorithm>
#include <vector>

template <class T> static void SafeRel(T*& p) { if (p) { p->Release(); p = nullptr; } }

struct RoomCB {
    float eyePos[4];      // xyz = OpenXR LOCAL eye pos, w = floorY
    float eyeQuat[4];     // xyzw
    float fovTan[4];      // tanL, tanR, tanU, tanD
    float hand0Pos[4];    // xyz, w = active(1/0)
    float hand0Fwd[4];    // xyz, w = isSelected(1/0)
    float hand1Pos[4];    // xyz, w = active(1/0)
    float hand1Fwd[4];    // xyz, w = isSelected(1/0)
    float flags[4];       // x = hasCube, y = linearize, z = timeSec, w = showEmitters
};
static_assert(sizeof(RoomCB) == 128, "RoomCB 16-byte aligned");

static const char* kMenuRoomHLSL = R"(
TextureCube skyCube : register(t0);
SamplerState smp : register(s0);
cbuffer CB : register(b0) {
    float4 eyePos;      // xyz, w = floorY
    float4 eyeQuat;     // xyzw
    float4 fovTan;      // tanL, tanR, tanU, tanD
    float4 hand0Pos;    // xyz, w = valid
    float4 hand0Fwd;    // xyz, w = selected
    float4 hand1Pos;    // xyz, w = valid
    float4 hand1Fwd;    // xyz, w = selected
    float4 flags;       // x = hasCube, y = linearize, z = timeSec, w = showEmitters
};

void VS(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {
    uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float3 qrot(float4 q, float3 v) {
    float3 t = 2.0 * cross(q.xyz, v);
    return v + q.w * t + cross(q.xyz, t);
}

// Crisp fallback procedural Cybertronian dome if cubemap asset is absent or theme 1 selected
float3 ProceduralBay(float3 d, float timeSec) {
    float horizon = exp(-abs(d.y) * 5.2);
    float upGlow  = saturate(d.y);
    float3 zenith = float3(0.015, 0.032, 0.062);
    float3 mid    = float3(0.035, 0.085, 0.145);
    float3 nadir  = float3(0.010, 0.016, 0.026);
    float3 c = lerp(d.y >= 0.0 ? zenith : nadir, mid, horizon * 0.85);
    float ang = atan2(d.x, -d.z);
    float pil = pow(saturate(cos(ang * 8.0) * 0.5 + 0.5), 14.0) * (1.0 - upGlow * 0.85);
    c += float3(0.05, 0.24, 0.38) * pil * (0.65 + 0.35 * sin(timeSec * 0.8 + ang * 2.0));
    float ring = exp(-pow((d.y - 0.36) * 28.0, 2.0)) * 0.45 + exp(-pow((d.y - 0.62) * 32.0, 2.0)) * 0.25;
    c += float3(0.08, 0.48, 0.72) * ring;
    return c;
}

float4 RenderEmitter(float3 ro, float3 rd, float3 hp, float3 hf, float selected, float bestT, float timeSec) {
    float3 a = hp - hf * 0.015;
    float3 b = hp + hf * 0.035;
    float3 ab = b - a;
    float3 ao = ro - a;
    float ab2 = dot(ab, ab);
    float dd = dot(rd, ab);
    float denom = ab2 - dd * dd;
    if (denom < 1e-6) return 0;
    float ra = dot(rd, ao);
    float aa = dot(ab, ao);
    float t = (ra * ab2 - dd * aa) / denom;
    float s = (t * dd + aa) / ab2;
    if (t <= 0.03 || t >= bestT || s < 0.0 || s > 1.0) return 0;
    float3 cpRay = ro + rd * t;
    float3 cpSeg = a + ab * s;
    float dist = length(cpRay - cpSeg);
    float radAt = lerp(0.022, 0.008, s);
    if (dist > radAt) return 0;
    float rim = saturate(dist / max(radAt, 0.001));
    float ring = exp(-pow((s - 0.72) * 5.0, 2.0)) + exp(-pow((s - 0.18) * 6.0, 2.0)) * 0.6;
    float edge = pow(rim, 1.4) * 0.85 + 0.25;
    float pulse = 0.85 + 0.15 * sin(timeSec * 3.0);
    float3 col = selected > 0.5 ? float3(0.22, 0.88, 1.0) : float3(0.10, 0.38, 0.52);
    float alpha = saturate((selected > 0.5 ? 0.85 : 0.45) * edge * (0.45 + 0.65 * ring) * pulse);
    return float4(col * (1.2 + ring), alpha);
}

float4 PS(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float3 localDir = normalize(float3(lerp(fovTan.x, fovTan.y, uv.x), lerp(fovTan.z, fovTan.w, uv.y), -1.0));
    float3 rd = normalize(qrot(eyeQuat, localDir));
    float3 ro = eyePos.xyz;

    float3 col;
    if (flags.x > 0.5) {
        // D3D11 cubemap sampled with -Z inverted to match OpenXR -Z forward
        col = skyCube.Sample(smp, float3(rd.x, rd.y, -rd.z)).rgb;
        // Subtle ambient readability vignette so bright map sections never wash out UI text
        col *= lerp(0.78, 0.90, saturate(abs(rd.y) * 0.9));
    } else {
        col = ProceduralBay(rd, flags.z);
    }

    float bestT = 1e6;
    float floorY = eyePos.w;
    // True 6-DoF 3D Cybertronian octagonal podium under the player's feet
    if (rd.y < -0.001 && ro.y > floorY) {
        float t = (floorY - ro.y) / rd.y;
        if (t > 0.05 && t < 35.0) {
            float3 p = ro + rd * t;
            float r = length(p.xz);
            float octR = max(max(abs(p.x), abs(p.z)), (abs(p.x) + abs(p.z)) * 0.70710678);
            if (octR < 2.52) {
                bestT = t;
                float2 g2 = abs(frac(p.xz * 2.0) - 0.5);
                float gridLine = smoothstep(0.47, 0.495, max(g2.x, g2.y));
                float rRing1 = smoothstep(0.020, 0.003, abs(r - 0.90));
                float rRing2 = smoothstep(0.022, 0.003, abs(r - 1.72));
                float outerCyan = smoothstep(0.038, 0.006, abs(octR - 2.36));
                float outerAmber = smoothstep(0.018, 0.004, abs(octR - 2.24)) *
                                   step(0.92, max(abs(normalize(p.xz + 1e-5).x), abs(normalize(p.xz + 1e-5).y)));
                float fadeEdge = 1.0 - smoothstep(2.38, 2.52, octR);

                float3 metal = float3(0.028, 0.044, 0.064) + col * 0.14;
                metal = lerp(metal, float3(0.06, 0.16, 0.24), gridLine * 0.45);
                metal += float3(0.05, 0.26, 0.36) * (rRing1 * 0.45 + rRing2 * 0.38);
                float pulse = 0.84 + 0.16 * sin(flags.z * 2.0);
                metal += float3(0.14, 0.78, 1.0) * outerCyan * 1.15 * pulse;
                metal += float3(1.0, 0.58, 0.14) * outerAmber * 0.90;
                col = lerp(col, metal, saturate(0.92 * fadeEdge));
            }
        }
    }

    if (flags.w > 0.5) {
        if (hand0Pos.w > 0.5) {
            float4 em0 = RenderEmitter(ro, rd, hand0Pos.xyz, hand0Fwd.xyz, hand0Fwd.w, bestT, flags.z);
            col = lerp(col, em0.rgb, em0.a);
        }
        if (hand1Pos.w > 0.5) {
            float4 em1 = RenderEmitter(ro, rd, hand1Pos.xyz, hand1Fwd.xyz, hand1Fwd.w, bestT, flags.z);
            col = lerp(col, em1.rgb, em1.a);
        }
    }

    if (flags.y > 0.5) col = pow(abs(col), 2.2);
    return float4(col, 1.0);
}
)";

static const int kThemeCount = 2;
static const wchar_t* const kThemeFiles[kThemeCount] = {
    L"menu_rooms\\wfc_cybertron.jpg",
    nullptr,   // Theme 1 = procedural Cybertron dome (0 cubemap VRAM)
};

struct MenuRoomState {
    bool initialized = false;
    bool failed = false;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11SamplerState* smp = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11ShaderResourceView* cubes[kThemeCount] = {};
    DWORD retryAt[kThemeCount] = {};
    bool loggedMiss[kThemeCount] = {};
};
static MenuRoomState g_mr;

static bool IsLowVA()
{
    MEMORYSTATUSEX ms = { sizeof(ms) };
    GlobalMemoryStatusEx(&ms);
    return ms.ullTotalVirtual <= (2560ULL << 20);
}

static ID3D11ShaderResourceView* LoadCubemapFromStripWIC(ID3D11Device* dev, const std::wstring& path)
{
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return nullptr;
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool didCoInit = (hrCo == S_OK || hrCo == S_FALSE);

    IWICImagingFactory* fac = nullptr;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICBitmapScaler* scaler = nullptr;
    IWICFormatConverter* conv = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;

    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac))) &&
        SUCCEEDED(fac->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame))) {
        UINT w = 0, h = 0;
        frame->GetSize(&w, &h);
        if (h >= 64 && w == h * 6) {
            IWICBitmapSource* src = frame;
            UINT targetS = h;
            if (IsLowVA() && h > 512) {
                targetS = 512;
                if (SUCCEEDED(fac->CreateBitmapScaler(&scaler)) &&
                    SUCCEEDED(scaler->Initialize(frame, targetS * 6, targetS, WICBitmapInterpolationModeFant))) {
                    src = scaler;
                } else {
                    targetS = h;
                }
            }
            if (SUCCEEDED(fac->CreateFormatConverter(&conv)) &&
                SUCCEEDED(conv->Initialize(src, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                const UINT S = targetS;
                const UINT W = S * 6;
                const UINT stride = W * 4;
                std::vector<uint8_t> rgba((size_t)stride * S);
                if (SUCCEEDED(conv->CopyPixels(nullptr, stride, (UINT)rgba.size(), rgba.data()))) {
                    D3D11_TEXTURE2D_DESC td = {};
                    td.Width = S;
                    td.Height = S;
                    td.MipLevels = 1;
                    td.ArraySize = 6;
                    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    td.SampleDesc = { 1, 0 };
                    td.Usage = D3D11_USAGE_IMMUTABLE;
                    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    td.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;

                    D3D11_SUBRESOURCE_DATA init[6] = {};
                    for (UINT f = 0; f < 6; ++f) {
                        init[f].pSysMem = rgba.data() + (size_t)f * S * 4;
                        init[f].SysMemPitch = stride;
                    }
                    ID3D11Texture2D* tex = nullptr;
                    if (SUCCEEDED(dev->CreateTexture2D(&td, init, &tex)) && tex) {
                        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
                        sd.Format = td.Format;
                        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
                        sd.TextureCube.MipLevels = 1;
                        dev->CreateShaderResourceView(tex, &sd, &srv);
                        tex->Release();
                    }
                    if (srv) Log("menuroom: loaded cubemap %ls (%ux%u per face%s)", path.c_str(), S, S,
                                 targetS < h ? ", 2 GB VA scaled" : "");
                }
            }
        } else {
            Log("menuroom: unexpected strip dimensions %ux%u for %ls", w, h, path.c_str());
        }
    }

    SafeRel(conv);
    SafeRel(scaler);
    SafeRel(frame);
    SafeRel(dec);
    SafeRel(fac);
    if (didCoInit) CoUninitialize();
    return srv;
}

bool MenuRoomInit(ID3D11Device* dev)
{
    if (g_mr.initialized) return true;
    if (g_mr.failed || !dev) return false;

    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    typedef HRESULT(WINAPI* pD3DCompileFn)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    auto compile = dc ? (pD3DCompileFn)GetProcAddress(dc, "D3DCompile") : nullptr;
    if (!compile) {
        Log("menuroom: d3dcompiler_47.dll not available");
        g_mr.failed = true;
        return false;
    }

    ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
    if (FAILED(compile(kMenuRoomHLSL, strlen(kMenuRoomHLSL), "menuroom", nullptr, nullptr, "VS", "vs_4_0", 0, 0, &vsb, &err)) ||
        FAILED(compile(kMenuRoomHLSL, strlen(kMenuRoomHLSL), "menuroom", nullptr, nullptr, "PS", "ps_4_0", 0, 0, &psb, &err))) {
        Log("menuroom: shader compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
        SafeRel(err); SafeRel(vsb); SafeRel(psb);
        g_mr.failed = true;
        return false;
    }
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g_mr.vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g_mr.ps);
    vsb->Release();
    psb->Release();

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    dev->CreateSamplerState(&sd, &g_mr.smp);

    D3D11_BUFFER_DESC bd = { sizeof(RoomCB), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
    dev->CreateBuffer(&bd, nullptr, &g_mr.cb);

    g_mr.initialized = g_mr.vs && g_mr.ps && g_mr.smp && g_mr.cb;
    if (!g_mr.initialized) g_mr.failed = true;
    Log("menuroom: D3D11 VR menu room %s", g_mr.initialized ? "ready" : "FAILED");
    return g_mr.initialized;
}

void MenuRoomShutdown()
{
    for (int i = 0; i < kThemeCount; ++i) { SafeRel(g_mr.cubes[i]); g_mr.retryAt[i] = 0; }
    SafeRel(g_mr.cb);
    SafeRel(g_mr.smp);
    SafeRel(g_mr.ps);
    SafeRel(g_mr.vs);
    g_mr.initialized = false;
    g_mr.failed = false;
}

bool MenuRoomHasTheme(int themeIdx)
{
    return themeIdx >= 0 && themeIdx < kThemeCount && g_mr.cubes[themeIdx] != nullptr;
}

bool MenuRoomRenderEye(ID3D11Device* dev, ID3D11DeviceContext* imm,
                       const MenuRoomEye& eye, const MenuRoomHands& hands,
                       int themeIdx, float floorY, float timeSec, bool linearize)
{
    if (!dev || !imm || !eye.rtv || !eye.width || !eye.height) return false;
    if (!MenuRoomInit(dev)) return false;

    const int ti = std::min(std::max(themeIdx, 0), kThemeCount - 1);
    DWORD now = GetTickCount();
    if (kThemeFiles[ti] && !g_mr.cubes[ti] && (!g_mr.retryAt[ti] || now - g_mr.retryAt[ti] > 3000)) {
        g_mr.retryAt[ti] = now | 1;
        std::wstring full = ModDir() + kThemeFiles[ti];
        g_mr.cubes[ti] = LoadCubemapFromStripWIC(dev, full);
        if (!g_mr.cubes[ti] && !g_mr.loggedMiss[ti]) {
            g_mr.loggedMiss[ti] = true;
            Log("menuroom: cubemap %ls not found (using procedural Cybertron dome)", full.c_str());
        }
    }

    ID3D11ShaderResourceView* cubeSrv = kThemeFiles[ti] ? g_mr.cubes[ti] : nullptr;

    ID3D11DeviceContext* dc = nullptr;
    if (FAILED(dev->CreateDeferredContext(0, &dc)) || !dc) return false;

    RoomCB c = {};
    c.eyePos[0] = eye.pos[0]; c.eyePos[1] = eye.pos[1]; c.eyePos[2] = eye.pos[2]; c.eyePos[3] = floorY;
    c.eyeQuat[0] = eye.quat[0]; c.eyeQuat[1] = eye.quat[1]; c.eyeQuat[2] = eye.quat[2]; c.eyeQuat[3] = eye.quat[3];
    c.fovTan[0] = eye.tanL; c.fovTan[1] = eye.tanR; c.fovTan[2] = eye.tanU; c.fovTan[3] = eye.tanD;
    c.hand0Pos[0] = hands.pos[0][0]; c.hand0Pos[1] = hands.pos[0][1]; c.hand0Pos[2] = hands.pos[0][2]; c.hand0Pos[3] = hands.valid[0] ? 1.0f : 0.0f;
    c.hand0Fwd[0] = hands.fwd[0][0]; c.hand0Fwd[1] = hands.fwd[0][1]; c.hand0Fwd[2] = hands.fwd[0][2]; c.hand0Fwd[3] = (hands.activeHand == 0) ? 1.0f : 0.0f;
    c.hand1Pos[0] = hands.pos[1][0]; c.hand1Pos[1] = hands.pos[1][1]; c.hand1Pos[2] = hands.pos[1][2]; c.hand1Pos[3] = hands.valid[1] ? 1.0f : 0.0f;
    c.hand1Fwd[0] = hands.fwd[1][0]; c.hand1Fwd[1] = hands.fwd[1][1]; c.hand1Fwd[2] = hands.fwd[1][2]; c.hand1Fwd[3] = (hands.activeHand == 1) ? 1.0f : 0.0f;
    c.flags[0] = cubeSrv ? 1.0f : 0.0f;
    c.flags[1] = linearize ? 1.0f : 0.0f;
    c.flags[2] = timeSec;
    c.flags[3] = hands.showEmitters ? 1.0f : 0.0f;

    dc->UpdateSubresource(g_mr.cb, 0, nullptr, &c, 0, 0);
    D3D11_VIEWPORT vp = { 0, 0, (float)eye.width, (float)eye.height, 0, 1 };
    dc->RSSetViewports(1, &vp);
    dc->OMSetRenderTargets(1, &eye.rtv, nullptr);
    dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    dc->VSSetShader(g_mr.vs, nullptr, 0);
    dc->PSSetShader(g_mr.ps, nullptr, 0);
    if (cubeSrv) dc->PSSetShaderResources(0, 1, &cubeSrv);
    dc->PSSetSamplers(0, 1, &g_mr.smp);
    dc->PSSetConstantBuffers(0, 1, &g_mr.cb);
    dc->Draw(3, 0);

    ID3D11CommandList* cl = nullptr;
    if (SUCCEEDED(dc->FinishCommandList(FALSE, &cl)) && cl) {
        imm->ExecuteCommandList(cl, TRUE);
        cl->Release();
    }
    dc->Release();
    return true;
}
