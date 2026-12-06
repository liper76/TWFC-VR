#include "common.h"
#include "sdk.h"
#include <d3d9.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

// Game/Engine helpers provided in game.cpp, camera.cpp
float GameCurrentNearClip();
int CameraLastRenderedSlot();

namespace {

// Dynamic D3DCompile typedef to avoid requiring external d3dcompiler import lib
struct ComBlobMinimal : public IUnknown {
    virtual void* STDMETHODCALLTYPE GetBufferPointer() = 0;
    virtual SIZE_T STDMETHODCALLTYPE GetBufferSize() = 0;
};

typedef HRESULT(WINAPI* PFN_D3DCompileRaw)(
    const void*, SIZE_T, const char*, const void*, void*,
    const char*, const char*, UINT, UINT, ComBlobMinimal**, ComBlobMinimal**);

const char kSdkVsHlsl[] = R"(
row_major float4x4 uWorld    : register(c0);
row_major float4x4 uViewProj : register(c4);
float4 uCamPos               : register(c8);
float4 uTint                 : register(c9);

struct VS_IN {
    float3 pos  : POSITION;
    float3 norm : NORMAL;
    float2 uv   : TEXCOORD0;
    float4 col  : COLOR0;
};

struct VS_OUT {
    float4 pos   : POSITION;
    float2 uv    : TEXCOORD0;
    float3 wNorm : TEXCOORD1;
    float3 wPos  : TEXCOORD2;
    float4 col   : COLOR0;
};

VS_OUT main(VS_IN v) {
    VS_OUT o;
    float4 wp = mul(float4(v.pos, 1.0f), uWorld);
    o.pos = mul(wp, uViewProj);
    o.uv = v.uv;
    o.wNorm = normalize(mul(float4(v.norm, 0.0f), uWorld).xyz);
    o.wPos = wp.xyz;
    o.col = float4(v.col.rgb * uTint.rgb, v.col.a * uTint.a);
    return o;
}
)";

const char kSdkPsHlsl[] = R"(
float4 uLightDir    : register(c0); // xyz normalized key light, w ambient
float4 uRimEmissive : register(c1); // xyz energon rim/glow, w emissive boost
float4 uTexFlags    : register(c2); // x = hasTex, y = doubleSided, z = camX, w = camY
float4 uCamExtra    : register(c3); // xyz = camPos
sampler2D uTex      : register(s0);

struct PS_IN {
    float2 uv    : TEXCOORD0;
    float3 wNorm : TEXCOORD1;
    float3 wPos  : TEXCOORD2;
    float4 col   : COLOR0;
};

float4 main(PS_IN i) : COLOR0 {
    float4 base = i.col;
    if (uTexFlags.x > 0.5f) {
        float4 t = tex2D(uTex, i.uv);
        base.rgb *= t.rgb;
        base.a *= t.a;
    }
    if (base.a < 0.05f) discard;

    float3 N = normalize(i.wNorm);
    float3 L = normalize(uLightDir.xyz);
    float ndl = dot(N, L);
    if (uTexFlags.y > 0.5f) ndl = abs(ndl);
    else ndl = max(ndl, 0.0f);

    float ndl2 = max(dot(N, normalize(float3(-0.4f, -0.6f, 0.4f))), 0.0f) * 0.35f;
    float3 V = normalize(uCamExtra.xyz - i.wPos);
    float fresnel = pow(saturate(1.0f - abs(dot(N, V))), 2.8f);

    float3 lit = base.rgb * (uLightDir.w + ndl * 0.95f + ndl2) + uRimEmissive.rgb * (fresnel * 0.28f);
    float3 glow = base.rgb * uRimEmissive.w;
    float3 res = lerp(lit, base.rgb * (1.0f + uRimEmissive.w * 0.8f), saturate(uRimEmissive.w * 0.65f)) + glow * 0.35f;
    return float4(res, base.a);
}
)";

struct GpuSubmesh {
    IDirect3DVertexBuffer9* vb = nullptr;
    IDirect3DIndexBuffer9*  ib = nullptr;
    uint32_t vertCount = 0;
    uint32_t primCount = 0;
    int32_t  texIndex = -1;
    uint32_t flags = 0;
    float    colorRgba[4] = { 1, 1, 1, 1 };
    float    emissiveBoost = 0.0f;
    std::string boneName;
};

struct GpuAsset {
    uint64_t assetUid = 0;
    std::vector<IDirect3DTexture9*> textures;
    std::vector<GpuSubmesh> submeshes;
};

std::mutex g_renMu;
IDirect3DDevice9* g_renDev = nullptr;
IDirect3DVertexShader9* g_vs = nullptr;
IDirect3DPixelShader9* g_ps = nullptr;
IDirect3DVertexDeclaration9* g_vdecl = nullptr;
IDirect3DStateBlock9* g_sb = nullptr;
std::unordered_map<uint64_t, GpuAsset> g_gpuCache;
bool g_shaderFailed = false;

// Active per-pass D3D9 surface tracking (D3D9 Render thread ONLY)
std::atomic<int> g_wantEyeSlot{ 2 };
bool g_passRendered = false;
thread_local bool t_inSdkRender = false;
int g_curDraws = 0;
int g_sceneDraws = 0;
IDirect3DSurface9* g_bbPtr = nullptr;
UINT g_bbW = 0, g_bbH = 0;
IDirect3DSurface9* g_curRT0 = nullptr;
IDirect3DSurface9* g_curDS = nullptr;
IDirect3DSurface9* g_trackRT0 = nullptr;
IDirect3DSurface9* g_trackDS = nullptr;
IDirect3DSurface9* g_sceneRT = nullptr;
IDirect3DSurface9* g_sceneDS = nullptr;
UINT g_sceneW = 0, g_sceneH = 0;
volatile long g_traceLeft = 0;
bool g_loggedFirstDraw = false;

void SafeReleaseIface(IUnknown* p)
{
    if (!p) return;
    __try { p->Release(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void ReleaseSceneSurfaces()
{
    SafeReleaseIface(g_sceneRT); g_sceneRT = nullptr;
    SafeReleaseIface(g_sceneDS); g_sceneDS = nullptr;
    g_trackRT0 = nullptr;
    g_trackDS = nullptr;
    g_curDraws = 0;
    g_sceneW = g_sceneH = 0;
    g_sceneDraws = 0;
}

void ReleaseCurrentSurfaces()
{
    SafeReleaseIface(g_curRT0); g_curRT0 = nullptr;
    SafeReleaseIface(g_curDS); g_curDS = nullptr;
}

void ReleaseGpuCacheLocked()
{
    for (auto& kv : g_gpuCache) {
        for (auto* t : kv.second.textures) SafeReleaseIface(t);
        for (auto& sm : kv.second.submeshes) {
            SafeReleaseIface(sm.vb);
            SafeReleaseIface(sm.ib);
        }
    }
    g_gpuCache.clear();
}

void ReleasePipelineObjectsLocked()
{
    ReleaseGpuCacheLocked();
    SafeReleaseIface(g_sb); g_sb = nullptr;
    SafeReleaseIface(g_vdecl); g_vdecl = nullptr;
    SafeReleaseIface(g_vs); g_vs = nullptr;
    SafeReleaseIface(g_ps); g_ps = nullptr;
    g_renDev = nullptr;
    g_shaderFailed = false;
}

PFN_D3DCompileRaw LoadD3DCompileFn()
{
    static PFN_D3DCompileRaw fn = nullptr;
    static bool tried = false;
    if (tried) return fn;
    tried = true;
    static const char* const kDlls[] = { "d3dcompiler_47.dll", "d3dcompiler_43.dll", "d3dcompiler_42.dll" };
    for (const char* dll : kDlls) {
        HMODULE m = LoadLibraryA(dll);
        if (m) {
            fn = (PFN_D3DCompileRaw)GetProcAddress(m, "D3DCompile");
            if (fn) {
                Log("sdk_render: loaded %s D3DCompile", dll);
                return fn;
            }
        }
    }
    Log("sdk_render: ERROR failed to locate D3DCompile DLL");
    return nullptr;
}

bool EnsurePipelineLocked(IDirect3DDevice9* dev)
{
    if (!dev) return false;
    if (g_renDev != dev) ReleasePipelineObjectsLocked();
    if (g_shaderFailed) return false;
    if (g_vs && g_ps && g_vdecl && g_sb) return true;

    g_renDev = dev;
    PFN_D3DCompileRaw compileFn = LoadD3DCompileFn();
    if (!compileFn) { g_shaderFailed = true; return false; }

    ComBlobMinimal *vsCode = nullptr, *psCode = nullptr, *err = nullptr;
    if (FAILED(compileFn(kSdkVsHlsl, sizeof(kSdkVsHlsl) - 1, "sdk_vs.hlsl", nullptr, nullptr,
                         "main", "vs_3_0", 0, 0, &vsCode, &err))) {
        Log("sdk_render: VS compile failed: %s", err ? (const char*)err->GetBufferPointer() : "unknown");
        SafeReleaseIface(err); SafeReleaseIface(vsCode);
        g_shaderFailed = true;
        return false;
    }
    SafeReleaseIface(err); err = nullptr;

    if (FAILED(compileFn(kSdkPsHlsl, sizeof(kSdkPsHlsl) - 1, "sdk_ps.hlsl", nullptr, nullptr,
                         "main", "ps_3_0", 0, 0, &psCode, &err))) {
        Log("sdk_render: PS compile failed: %s", err ? (const char*)err->GetBufferPointer() : "unknown");
        SafeReleaseIface(err); SafeReleaseIface(vsCode); SafeReleaseIface(psCode);
        g_shaderFailed = true;
        return false;
    }
    SafeReleaseIface(err);

    HRESULT hr = dev->CreateVertexShader((const DWORD*)vsCode->GetBufferPointer(), &g_vs);
    if (SUCCEEDED(hr)) hr = dev->CreatePixelShader((const DWORD*)psCode->GetBufferPointer(), &g_ps);
    SafeReleaseIface(vsCode);
    SafeReleaseIface(psCode);
    if (FAILED(hr) || !g_vs || !g_ps) {
        ReleasePipelineObjectsLocked();
        g_shaderFailed = true;
        return false;
    }

    static const D3DVERTEXELEMENT9 kElems[] = {
        { 0, 0,  D3DDECLTYPE_FLOAT3,   D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
        { 0, 12, D3DDECLTYPE_FLOAT3,   D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_NORMAL,   0 },
        { 0, 24, D3DDECLTYPE_FLOAT2,   D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
        { 0, 32, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR,    0 },
        D3DDECL_END()
    };
    if (FAILED(dev->CreateVertexDeclaration(kElems, &g_vdecl)) ||
        FAILED(dev->CreateStateBlock(D3DSBT_ALL, &g_sb))) {
        ReleasePipelineObjectsLocked();
        g_shaderFailed = true;
        return false;
    }

    Log("sdk_render: D3D9 shader pipeline initialized (%p)", dev);
    return true;
}

IDirect3DTexture9* UploadRgbaTexture(IDirect3DDevice9* dev, const WfcbTexture& src)
{
    if (!dev || !src.width || !src.height || src.rgba.size() < (size_t)src.width * src.height * 4)
        return nullptr;

    auto fillSys = [&](IDirect3DTexture9* t) -> bool {
        D3DLOCKED_RECT lr = {};
        if (FAILED(t->LockRect(0, &lr, nullptr, 0))) return false;
        for (uint32_t y = 0; y < src.height; ++y) {
            uint8_t* dst = (uint8_t*)lr.pBits + (size_t)y * lr.Pitch;
            const uint8_t* sp = src.rgba.data() + (size_t)y * src.width * 4u;
            for (uint32_t x = 0; x < src.width; ++x) {
                dst[x * 4 + 0] = sp[x * 4 + 2]; // B
                dst[x * 4 + 1] = sp[x * 4 + 1]; // G
                dst[x * 4 + 2] = sp[x * 4 + 0]; // R
                dst[x * 4 + 3] = sp[x * 4 + 3]; // A
            }
        }
        t->UnlockRect(0);
        return true;
    };

    IDirect3DTexture9* tex = nullptr;
    if (SUCCEEDED(dev->CreateTexture(src.width, src.height, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, nullptr)) && tex) {
        if (fillSys(tex)) return tex;
        SafeReleaseIface(tex);
    }

    IDirect3DTexture9* sys = nullptr;
    if (SUCCEEDED(dev->CreateTexture(src.width, src.height, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr)) && sys) {
        if (fillSys(sys) &&
            SUCCEEDED(dev->CreateTexture(src.width, src.height, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, nullptr)) && tex) {
            if (SUCCEEDED(dev->UpdateTexture(sys, tex))) {
                SafeReleaseIface(sys);
                return tex;
            }
            SafeReleaseIface(tex);
            tex = nullptr;
        }
        SafeReleaseIface(sys);
    }
    return nullptr;
}

const GpuAsset* EnsureGpuAssetLocked(IDirect3DDevice9* dev, const WfcbAsset* ast)
{
    if (!dev || !ast || !ast->loaded || !ast->assetUid) return nullptr;
    auto it = g_gpuCache.find(ast->assetUid);
    if (it != g_gpuCache.end()) return &it->second;

    GpuAsset ga;
    ga.assetUid = ast->assetUid;
    ga.textures.reserve(ast->textures.size());
    for (const auto& t : ast->textures) {
        ga.textures.push_back(UploadRgbaTexture(dev, t));
    }

    for (const auto& sm : ast->submeshes) {
        if (sm.vertices.empty() || sm.indices.size() < 3) continue;
        GpuSubmesh gsm;
        gsm.vertCount = (uint32_t)sm.vertices.size();
        gsm.primCount = (uint32_t)(sm.indices.size() / 3);
        gsm.texIndex = sm.texIndex;
        gsm.flags = sm.flags;
        memcpy(gsm.colorRgba, sm.colorRgba, sizeof(gsm.colorRgba));
        gsm.emissiveBoost = sm.emissiveBoost;
        gsm.boneName = sm.boneName;

        UINT vbSz = gsm.vertCount * sizeof(WfcbVertex);
        UINT ibSz = (uint32_t)sm.indices.size() * sizeof(uint32_t);
        if (FAILED(dev->CreateVertexBuffer(vbSz, D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &gsm.vb, nullptr))) continue;
        if (FAILED(dev->CreateIndexBuffer(ibSz, D3DUSAGE_WRITEONLY, D3DFMT_INDEX32, D3DPOOL_DEFAULT, &gsm.ib, nullptr))) {
            SafeReleaseIface(gsm.vb);
            continue;
        }
        void* vp = nullptr;
        if (SUCCEEDED(gsm.vb->Lock(0, vbSz, &vp, 0)) && vp) {
            memcpy(vp, sm.vertices.data(), vbSz);
            gsm.vb->Unlock();
        }
        void* ip = nullptr;
        if (SUCCEEDED(gsm.ib->Lock(0, ibSz, &ip, 0)) && ip) {
            memcpy(ip, sm.indices.data(), ibSz);
            gsm.ib->Unlock();
        }
        ga.submeshes.push_back(std::move(gsm));
    }

    auto res = g_gpuCache.emplace(ast->assetUid, std::move(ga));
    Log("sdk_render: uploaded GPU asset uid=%llu (tex=%zu sub=%zu)",
        (unsigned long long)ast->assetUid, res.first->second.textures.size(), res.first->second.submeshes.size());
    return &res.first->second;
}

void Mat4Mul(const float A[16], const float B[16], float out[16])
{
    float tmp[16];
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            tmp[r * 4 + c] = A[r * 4 + 0] * B[0 * 4 + c] +
                             A[r * 4 + 1] * B[1 * 4 + c] +
                             A[r * 4 + 2] * B[2 * 4 + c] +
                             A[r * 4 + 3] * B[3 * 4 + c];
        }
    }
    memcpy(out, tmp, sizeof(tmp));
}

bool BuildViewProj(int eyeSlot, float vpW, float vpH, float outViewProj[16], float outCamPos[4])
{
    float loc[3] = {};
    int rot[3] = {};
    float fovDeg = 90.0f;
    if (!CameraGetLastRenderedPov(eyeSlot, loc, rot, fovDeg)) {
        if (!CameraGetLastRenderedPov(2, loc, rot, fovDeg)) {
            if (!CameraGetLastRenderedPov(0, loc, rot, fovDeg)) return false;
        }
    }

    outCamPos[0] = loc[0];
    outCamPos[1] = loc[1];
    outCamPos[2] = loc[2];
    outCamPos[3] = 1.0f;

    constexpr float kUURotToRad = 6.28318530718f / 65536.0f;
    float pitch = rot[0] * kUURotToRad;
    float yaw   = rot[1] * kUURotToRad;
    float roll  = rot[2] * kUURotToRad;

    float cp = cosf(pitch), sp = sinf(pitch);
    float cy = cosf(yaw),   sy = sinf(yaw);
    float cr = cosf(roll),  sr = sinf(roll);

    float F[3]  = { cp * cy, cp * sy, sp };
    float R0[3] = { -sy, cy, 0.0f };
    float U0[3] = { -sp * cy, -sp * sy, cp };

    float R[3] = { R0[0] * cr - U0[0] * sr, R0[1] * cr - U0[1] * sr, R0[2] * cr - U0[2] * sr };
    float U[3] = { R0[0] * sr + U0[0] * cr, R0[1] * sr + U0[1] * cr, R0[2] * sr + U0[2] * cr };

    auto dot = [](const float a[3], const float b[3]) {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    };

    float V[16] = {
        R[0], U[0], F[0], 0.0f,
        R[1], U[1], F[1], 0.0f,
        R[2], U[2], F[2], 0.0f,
        -dot(loc, R), -dot(loc, U), -dot(loc, F), 1.0f
    };

    float aspect = (vpH > 1.0f) ? (vpW / vpH) : 1.0f;
    float nearZ = GameCurrentNearClip();
    if (nearZ < 1.0f || nearZ > 500.0f) nearZ = 20.0f;
    float farZ = 100000.0f;
    float tanHalfX = tanf(std::max(15.0f, std::min(165.0f, fovDeg)) * (3.1415926535f / 360.0f));
    float xScale = 1.0f / std::max(0.05f, tanHalfX);
    float yScale = aspect * xScale;
    float zScale = farZ / (farZ - nearZ);
    float zTrans = -nearZ * farZ / (farZ - nearZ);

    float P[16] = {
        xScale, 0.0f,   0.0f,   0.0f,
        0.0f,   yScale, 0.0f,   0.0f,
        0.0f,   0.0f,   zScale, 1.0f,
        0.0f,   0.0f,   zTrans, 0.0f
    };

    Mat4Mul(V, P, outViewProj);
    return true;
}

void DrawSubmeshList(IDirect3DDevice9* dev, const GpuAsset& ga, const float baseMat[16],
                     const float tintRgb[4], uint32_t energonRgb, const SdkRenderAttachItem* attachItem)
{
    float er = ((energonRgb >> 16) & 0xFF) / 255.0f;
    float eg = ((energonRgb >> 8) & 0xFF) / 255.0f;
    float eb = (energonRgb & 0xFF) / 255.0f;

    for (size_t idx = 0; idx < ga.submeshes.size(); ++idx) {
        const auto& sm = ga.submeshes[idx];
        if (!sm.vb || !sm.ib || sm.primCount == 0) continue;

        float worldMat[16];
        if (attachItem && !sm.boneName.empty()) {
            if (idx >= attachItem->subMats.size() || !attachItem->subMats[idx].valid)
                continue;
            memcpy(worldMat, attachItem->subMats[idx].m, sizeof(worldMat));
        } else {
            memcpy(worldMat, baseMat, sizeof(worldMat));
        }

        dev->SetVertexShaderConstantF(0, worldMat, 4);

        float tint[4] = {
            sm.colorRgba[0] * tintRgb[0],
            sm.colorRgba[1] * tintRgb[1],
            sm.colorRgba[2] * tintRgb[2],
            sm.colorRgba[3] * tintRgb[3]
        };
        dev->SetVertexShaderConstantF(9, tint, 1);

        IDirect3DTexture9* tex = (sm.texIndex >= 0 && sm.texIndex < (int)ga.textures.size())
                                 ? ga.textures[sm.texIndex] : nullptr;
        dev->SetTexture(0, tex);

        float rim[4] = { er, eg, eb, sm.emissiveBoost };
        float flags[4] = { tex ? 1.0f : 0.0f, (sm.flags & kWfcbSubDoubleSided) ? 1.0f : 0.0f, 0.0f, 0.0f };
        dev->SetPixelShaderConstantF(1, rim, 1);
        dev->SetPixelShaderConstantF(2, flags, 1);

        const bool isAdd = (sm.flags & kWfcbSubAdditive) != 0;
        const bool blend = isAdd || tint[3] < 0.99f;
        dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, blend ? TRUE : FALSE);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        dev->SetRenderState(D3DRS_DESTBLEND, isAdd ? D3DBLEND_ONE : D3DBLEND_INVSRCALPHA);
        dev->SetRenderState(D3DRS_ZWRITEENABLE, isAdd ? FALSE : TRUE);

        dev->SetStreamSource(0, sm.vb, 0, sizeof(WfcbVertex));
        dev->SetIndices(sm.ib);
        dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, sm.vertCount, 0, sm.primCount);
    }
}

void RenderCustomWorldNow(IDirect3DDevice9* dev, IDirect3DSurface9* rt, IDirect3DSurface9* ds, UINT w, UINT h, int eyeSlot)
{
    if (!dev || !rt || !ds || w < 64 || h < 64) return;

    float anchor[3] = {};
    const WfcbAsset* mapAsset = SdkGetActiveMapRenderAsset(anchor);
    std::vector<SdkRenderAttachItem> attaches = SdkGetActiveCharAttachments();
    if (!mapAsset && attaches.empty()) return;

    float viewProj[16] = {}, camPos[4] = {};
    if (!BuildViewProj(eyeSlot, (float)w, (float)h, viewProj, camPos)) return;
    static int s_povLog = 0;
    if (s_povLog < 3 && !attaches.empty()) {
        s_povLog++;
        float loc[3] = {}, fov = 0.0f;
        int rot[3] = {};
        CameraGetLastRenderedPov(eyeSlot, loc, rot, fov);
        Log("sdk_render: pov eye=%d cam=(%.1f %.1f %.1f) rot=(%d %d %d) fov=%.1f near=%.1f",
            eyeSlot, loc[0], loc[1], loc[2], rot[0], rot[1], rot[2], fov, GameCurrentNearClip());
    }

    std::lock_guard<std::mutex> lk(g_renMu);
    if (!EnsurePipelineLocked(dev)) return;

    struct ReentryGuard {
        bool& f;
        ReentryGuard(bool& b) : f(b) { f = true; }
        ~ReentryGuard() { f = false; }
    } rguard(t_inSdkRender);

    if (FAILED(g_sb->Capture())) return;

    dev->SetRenderTarget(0, rt);
    dev->SetDepthStencilSurface(ds);
    D3DVIEWPORT9 vp = { 0, 0, w, h, 0.0f, 1.0f };
    dev->SetViewport(&vp);

    dev->SetVertexDeclaration(g_vdecl);
    dev->SetVertexShader(g_vs);
    dev->SetPixelShader(g_ps);

    dev->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0x0Fu);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);

    dev->SetVertexShaderConstantF(4, viewProj, 4);
    dev->SetVertexShaderConstantF(8, camPos, 1);

    float lightDir[4] = { 0.45f, 0.35f, 0.82f, 0.62f };
    dev->SetPixelShaderConstantF(0, lightDir, 1);
    dev->SetPixelShaderConstantF(3, camPos, 1);

    if (mapAsset) {
        const GpuAsset* ga = EnsureGpuAssetLocked(dev, mapAsset);
        if (ga) {
            float mapWorld[16] = {
                1, 0, 0, 0,
                0, 1, 0, 0,
                0, 0, 1, 0,
                anchor[0], anchor[1], anchor[2], 1
            };
            float neutralTint[4] = { 1, 1, 1, 1 };
            DrawSubmeshList(dev, *ga, mapWorld, neutralTint, 0x40E0FFu, nullptr);
        }
    }

    for (const auto& it : attaches) {
        const GpuAsset* ga = EnsureGpuAssetLocked(dev, it.asset);
        if (!ga) continue;
        float idMat[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
        float pr = ((it.primaryRgb >> 16) & 0xFF) / 255.0f;
        float pg = ((it.primaryRgb >> 8) & 0xFF) / 255.0f;
        float pb = (it.primaryRgb & 0xFF) / 255.0f;
        float tint[4] = { 0.45f + 0.55f * pr, 0.45f + 0.55f * pg, 0.45f + 0.55f * pb, 1.0f };
        DrawSubmeshList(dev, *ga, idMat, tint, it.energonRgb, &it);
    }

    g_sb->Apply();

    if (!g_loggedFirstDraw) {
        g_loggedFirstDraw = true;
        D3DSURFACE_DESC rd = {}, dd = {};
        rt->GetDesc(&rd);
        ds->GetDesc(&dd);
        Log("sdk_render: FIRST 3D CUSTOM PASS OK (eye=%d %ux%u rtFmt=%d dsFmt=%d map=%d attach=%zu)",
            eyeSlot, w, h, (int)rd.Format, (int)dd.Format, mapAsset ? 1 : 0, attaches.size());
    }
}

void UpdateBackBufferRef(IDirect3DDevice9* dev)
{
    IDirect3DSurface9* bb = nullptr;
    if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
        D3DSURFACE_DESC d = {};
        if (SUCCEEDED(bb->GetDesc(&d))) {
            g_bbW = d.Width;
            g_bbH = d.Height;
        }
        g_bbPtr = bb;
        bb->Release();
    }
}

bool WantCustomRenderThisFrame()
{
    return SdkHasAnyRenderWork() && !GfxOverlayMenuActive();
}

} // namespace

void SdkInvalidateRenderAssets()
{
    std::lock_guard<std::mutex> lk(g_renMu);
    ReleaseGpuCacheLocked();
    g_loggedFirstDraw = false;
}

void SdkD3D9OnDeviceLost()
{
    ReleaseSceneSurfaces();
    ReleaseCurrentSurfaces();
    g_bbPtr = nullptr;
    g_bbW = g_bbH = 0;
    std::lock_guard<std::mutex> lk(g_renMu);
    ReleasePipelineObjectsLocked();
    g_loggedFirstDraw = false;
}

void SdkD3D9BeginViewportPass(int eyeSlot)
{
    g_wantEyeSlot.store(eyeSlot, std::memory_order_relaxed);
}

void SdkD3D9EndViewportPass()
{
    // Intentionally empty: all D3D9 COM surface releases happen strictly on the D3D9 thread in NotifyEndScene.
}

void SdkD3D9RenderTrace(int frames)
{
    InterlockedExchange(&g_traceLeft, frames > 0 ? frames : 0);
}

void SdkD3D9NotifyDraw(IDirect3DDevice9* dev, bool colorEnabled)
{
    if (t_inSdkRender || !dev || g_passRendered || !WantCustomRenderThisFrame()) return;
    if (!g_bbPtr || g_bbW == 0) UpdateBackBufferRef(dev);

    if (!g_curRT0) dev->GetRenderTarget(0, &g_curRT0);
    if (!g_curDS)  dev->GetDepthStencilSurface(&g_curDS);

    if (!g_curRT0 || !g_curDS || !colorEnabled) return;
    if (g_curRT0 == g_bbPtr) return;

    if (g_curRT0 == g_trackRT0 && g_curDS == g_trackDS) {
        g_curDraws++;
        if (g_curDraws > g_sceneDraws) {
            if (g_sceneRT != g_curRT0) {
                SafeReleaseIface(g_sceneRT);
                g_sceneRT = g_curRT0;
                g_sceneRT->AddRef();
            }
            if (g_sceneDS != g_curDS) {
                SafeReleaseIface(g_sceneDS);
                g_sceneDS = g_curDS;
                g_sceneDS->AddRef();
            }
            g_sceneDraws = g_curDraws;
        }
        return;
    }

    D3DSURFACE_DESC rd = {}, dd = {};
    if (FAILED(g_curRT0->GetDesc(&rd)) || FAILED(g_curDS->GetDesc(&dd))) return;
    if (g_bbW >= 640 && (rd.Width < g_bbW * 3 / 4 || rd.Height < g_bbH * 3 / 4)) return;
    if (dd.Width != rd.Width || dd.Height != rd.Height) return;

    g_trackRT0 = g_curRT0;
    g_trackDS = g_curDS;
    g_curDraws = 1;
    if (!g_sceneRT || !g_sceneDS || g_curDraws > g_sceneDraws) {
        ReleaseSceneSurfaces();
        g_trackRT0 = g_curRT0;
        g_trackDS = g_curDS;
        g_curDraws = 1;
        g_sceneRT = g_curRT0; g_sceneRT->AddRef();
        g_sceneDS = g_curDS;  g_sceneDS->AddRef();
        g_sceneW = rd.Width;
        g_sceneH = rd.Height;
        g_sceneDraws = 1;
    }
}

void SdkD3D9NotifyTargetChange(IDirect3DDevice9* dev, IDirect3DSurface9* nextRT0, bool rtChange,
                               IDirect3DSurface9* nextDS, bool dsChange)
{
    if (t_inSdkRender || !dev) return;
    if (!g_bbPtr || g_bbW == 0) UpdateBackBufferRef(dev);

    const int eyeSlot = g_wantEyeSlot.load(std::memory_order_relaxed);
    if (g_traceLeft > 0) {
        D3DSURFACE_DESC rd = {}, dd = {};
        if (nextRT0) nextRT0->GetDesc(&rd);
        if (nextDS) nextDS->GetDesc(&dd);
        Log("sdk_d3dtrace: eye=%d cur=%d best=%d bb=%p(%ux%u) %s=%p(%ux%u f%d)",
            eyeSlot, g_curDraws, g_sceneDraws, g_bbPtr, g_bbW, g_bbH,
            rtChange ? "RT0" : "DS",
            rtChange ? (void*)nextRT0 : (void*)nextDS,
            rtChange ? rd.Width : dd.Width, rtChange ? rd.Height : dd.Height,
            rtChange ? (int)rd.Format : (int)dd.Format);
    }

    if (!g_passRendered && g_sceneDS && g_sceneDraws >= 8 && WantCustomRenderThisFrame()) {
        // Primary trigger: right onto final tonemapped BackBuffer while scene DepthStencil is bound, before GFx 2D HUD
        if (g_curRT0 && g_curRT0 == g_bbPtr && dsChange && g_curDS == g_sceneDS && nextDS != g_sceneDS) {
            RenderCustomWorldNow(dev, g_bbPtr, g_sceneDS, g_bbW, g_bbH, eyeSlot);
            g_passRendered = true;
        }
        // Fallback trigger: main scene RT (highest draw count pass, NOT intermediate filter RT) before BackBuffer
        else if (rtChange && g_curRT0 && g_curRT0 == g_sceneRT && nextRT0 == g_bbPtr) {
            RenderCustomWorldNow(dev, g_sceneRT, g_sceneDS, g_sceneW, g_sceneH, eyeSlot);
            g_passRendered = true;
        }
    }

    if (rtChange) {
        SafeReleaseIface(g_curRT0);
        g_curRT0 = nextRT0;
        if (g_curRT0) g_curRT0->AddRef();
        g_curDraws = 0;
        g_trackRT0 = nullptr;
    }
    if (dsChange) {
        SafeReleaseIface(g_curDS);
        g_curDS = nextDS;
        if (g_curDS) g_curDS->AddRef();
        g_curDraws = 0;
        g_trackDS = nullptr;
    }
}

void SdkD3D9NotifyEndScene(IDirect3DDevice9* dev)
{
    if (t_inSdkRender) return;
    if (g_traceLeft > 0) InterlockedDecrement(&g_traceLeft);
    if (dev && !g_passRendered && g_sceneRT && g_sceneDS && g_sceneDraws >= 8 && WantCustomRenderThisFrame()) {
        RenderCustomWorldNow(dev, g_sceneRT, g_sceneDS, g_sceneW, g_sceneH, g_wantEyeSlot.load(std::memory_order_relaxed));
    }
    g_passRendered = false;
    ReleaseSceneSurfaces();
}

void SdkRenderD3D9World(IDirect3DDevice9* dev, int eyeSlot)
{
    if (!dev || !g_sceneRT || !g_sceneDS) return;
    RenderCustomWorldNow(dev, g_sceneRT, g_sceneDS, g_sceneW, g_sceneH, eyeSlot);
}
