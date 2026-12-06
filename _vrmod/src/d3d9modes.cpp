// The game only accepts a resolution that is in the adapter's display mode list. Append the VR render
// resolution (e.g. 1800x1800) to the list D3D9 (dgVoodoo) reports, so the registry override is accepted.
// Also keeps the game's D3D9 device: D3D9Flush() makes the draws issued so far reach D3D11 now (see gfx.cpp).
#include "common.h"
#include "sdk.h"
#include <d3d9.h>
#include <vector>
#include "MinHook.h"

extern volatile long g_traceFrames;   // d3dtrace.cpp

typedef IDirect3D9*(WINAPI* PFN_Create9)(UINT);
typedef UINT(STDMETHODCALLTYPE* PFN_ModeCount)(IDirect3D9*, UINT, D3DFORMAT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_EnumModes)(IDirect3D9*, UINT, D3DFORMAT, UINT, D3DDISPLAYMODE*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateDevice)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*,
                                                     IDirect3DDevice9**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_Reset)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_SetRT)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_SetDS)(IDirect3DDevice9*, IDirect3DSurface9*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_EndScene)(IDirect3DDevice9*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_DrawPrim)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_DrawIdxPrim)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_DrawPrimUP)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_DrawIdxPrimUP)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*, D3DFORMAT,
                                                      const void*, UINT);
static PFN_Create9 g_origCreate9;
static PFN_ModeCount g_origModeCount;
static PFN_EnumModes g_origEnumModes;
static PFN_CreateDevice g_origCreateDevice;
static PFN_Reset g_origReset;
static PFN_SetRT g_origSetRT;
static PFN_SetDS g_origSetDS;
static PFN_EndScene g_origEndScene;
static PFN_DrawPrim g_origDrawPrim;
static PFN_DrawIdxPrim g_origDrawIdxPrim;
static PFN_DrawPrimUP g_origDrawPrimUP;
static PFN_DrawIdxPrimUP g_origDrawIdxPrimUP;
static IDirect3DDevice9* g_dev;
static IDirect3DQuery9* g_flushQuery;
int g_hudFlush = 1;   // debug "hudflush": 0 off, 1 an event query, 2 the query and a flush of the command buffer

static bool Enabled() { return g_cfg.renderWidth > 0 && g_cfg.renderHeight > 0; }

static UINT STDMETHODCALLTYPE HookModeCount(IDirect3D9* d, UINT adapter, D3DFORMAT fmt)
{
    UINT n = g_origModeCount(d, adapter, fmt);
    return n ? n + 1 : n;
}

static HRESULT STDMETHODCALLTYPE HookEnumModes(IDirect3D9* d, UINT adapter, D3DFORMAT fmt, UINT mode, D3DDISPLAYMODE* out)
{
    UINT n = g_origModeCount(d, adapter, fmt);
    if (n && mode == n && out) {
        D3DDISPLAYMODE last = {};
        g_origEnumModes(d, adapter, fmt, n - 1, &last);
        out->Width = g_cfg.renderWidth;
        out->Height = g_cfg.renderHeight;
        out->RefreshRate = last.RefreshRate;
        out->Format = last.Format;
        static bool logged;
        if (!logged) { Log("d3d9: added display mode %ux%u@%u", out->Width, out->Height, out->RefreshRate); logged = true; }
        return D3D_OK;
    }
    return g_origEnumModes(d, adapter, fmt, mode, out);
}

static void NotifySdkDraw(IDirect3DDevice9* d)
{
    if (!SdkHasAnyRenderWork()) return;
    DWORD cw = 0x0Fu;
    d->GetRenderState(D3DRS_COLORWRITEENABLE, &cw);
    SdkD3D9NotifyDraw(d, (cw & 7) != 0);
}

static HRESULT STDMETHODCALLTYPE HookReset(IDirect3DDevice9* d, D3DPRESENT_PARAMETERS* pp)
{
    SdkD3D9OnDeviceLost();
    return g_origReset(d, pp);
}

static HRESULT STDMETHODCALLTYPE HookSetRT(IDirect3DDevice9* d, DWORD idx, IDirect3DSurface9* rt)
{
    if (idx == 0) SdkD3D9NotifyTargetChange(d, rt, true, nullptr, false);
    return g_origSetRT(d, idx, rt);
}

static HRESULT STDMETHODCALLTYPE HookSetDS(IDirect3DDevice9* d, IDirect3DSurface9* ds)
{
    SdkD3D9NotifyTargetChange(d, nullptr, false, ds, true);
    return g_origSetDS(d, ds);
}

static HRESULT STDMETHODCALLTYPE HookEndScene(IDirect3DDevice9* d)
{
    SdkD3D9NotifyEndScene(d);
    return g_origEndScene(d);
}

static HRESULT STDMETHODCALLTYPE HookDrawPrim(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT start, UINT n)
{
    if (g_traceFrames > 0) Log("trace: d3d9 DrawPrimitive %u", n);
    NotifySdkDraw(d);
    return g_origDrawPrim(d, t, start, n);
}

static HRESULT STDMETHODCALLTYPE HookDrawIdxPrim(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, INT base, UINT minIdx, UINT verts,
                                                 UINT start, UINT n)
{
    if (g_traceFrames > 0) Log("trace: d3d9 DrawIndexedPrimitive %u", n);
    NotifySdkDraw(d);
    return g_origDrawIdxPrim(d, t, base, minIdx, verts, start, n);
}

static HRESULT STDMETHODCALLTYPE HookDrawPrimUP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT n, const void* v, UINT stride)
{
    if (g_traceFrames > 0) Log("trace: d3d9 DrawPrimitiveUP %u", n);
    NotifySdkDraw(d);
    return g_origDrawPrimUP(d, t, n, v, stride);
}

static HRESULT STDMETHODCALLTYPE HookDrawIdxPrimUP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT minIdx, UINT verts, UINT n,
                                                   const void* idx, D3DFORMAT fmt, const void* v, UINT stride)
{
    if (g_traceFrames > 0) Log("trace: d3d9 DrawIndexedPrimitiveUP %u", n);
    NotifySdkDraw(d);
    return g_origDrawIdxPrimUP(d, t, minIdx, verts, n, idx, fmt, v, stride);
}

static HRESULT STDMETHODCALLTYPE HookCreateDevice(IDirect3D9* d, UINT adapter, D3DDEVTYPE type, HWND wnd, DWORD flags,
                                                  D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out)
{
    HRESULT hr = g_origCreateDevice(d, adapter, type, wnd, flags, pp, out);
    if (SUCCEEDED(hr) && out && *out) {
        g_dev = *out;
        if (g_flushQuery) g_flushQuery->Release();
        g_flushQuery = nullptr;
        g_dev->CreateQuery(D3DQUERYTYPE_EVENT, &g_flushQuery);
        if (!g_origDrawPrim) {
            void** vt = *(void***)g_dev;
            MH_CreateHook(vt[16], (void*)HookReset, (void**)&g_origReset);
            MH_CreateHook(vt[37], (void*)HookSetRT, (void**)&g_origSetRT);
            MH_CreateHook(vt[39], (void*)HookSetDS, (void**)&g_origSetDS);
            MH_CreateHook(vt[42], (void*)HookEndScene, (void**)&g_origEndScene);
            MH_CreateHook(vt[81], (void*)HookDrawPrim, (void**)&g_origDrawPrim);
            MH_CreateHook(vt[82], (void*)HookDrawIdxPrim, (void**)&g_origDrawIdxPrim);
            MH_CreateHook(vt[83], (void*)HookDrawPrimUP, (void**)&g_origDrawPrimUP);
            MH_CreateHook(vt[84], (void*)HookDrawIdxPrimUP, (void**)&g_origDrawIdxPrimUP);
            MH_EnableHook(vt[16]);
            MH_EnableHook(vt[37]);
            MH_EnableHook(vt[39]);
            MH_EnableHook(vt[42]);
            for (int i = 81; i <= 84; i++) MH_EnableHook(vt[i]);
        }
        Log("d3d9: device %p, flush query %p", g_dev, g_flushQuery);
    }
    return hr;
}

static IDirect3D9* WINAPI HookCreate9(UINT sdk)
{
    IDirect3D9* d = g_origCreate9(sdk);
    if (d && !g_origCreateDevice) {
        void** vt = *(void***)d;
        if (Enabled()) {
            MH_CreateHook(vt[6], (void*)HookModeCount, (void**)&g_origModeCount);
            MH_CreateHook(vt[7], (void*)HookEnumModes, (void**)&g_origEnumModes);
            MH_EnableHook(vt[6]);
            MH_EnableHook(vt[7]);
            Log("d3d9: mode list hooks installed");
        }
        MH_CreateHook(vt[16], (void*)HookCreateDevice, (void**)&g_origCreateDevice);
        MH_EnableHook(vt[16]);
    }
    return d;
}

void D3D9Flush()
{
    if (!g_flushQuery || !g_hudFlush) return;
    g_flushQuery->Issue(D3DISSUE_END);
    if (g_hudFlush >= 2) g_flushQuery->GetData(nullptr, 0, D3DGETDATA_FLUSH);
}

// ---- UTexture2D pixel reader (extracts real in-game weapon/grenade icons onto wheel & wrist dock) ----
static void DxtBlock(const uint8_t* b, int fmt, uint32_t out[16])
{
    const uint8_t* cb = fmt == 1 ? b : b + 8;
    const unsigned c0 = cb[0] | cb[1] << 8, c1 = cb[2] | cb[3] << 8;
    int p[4][4];
    auto unpack = [](unsigned c, int* o) {
        o[0] = (c >> 11 & 31) * 255 / 31;
        o[1] = (c >> 5 & 63) * 255 / 63;
        o[2] = (c & 31) * 255 / 31;
        o[3] = 255;
    };
    unpack(c0, p[0]);
    unpack(c1, p[1]);
    if (fmt != 1 || c0 > c1) {
        for (int k = 0; k < 3; k++) { p[2][k] = (2 * p[0][k] + p[1][k]) / 3; p[3][k] = (p[0][k] + 2 * p[1][k]) / 3; }
        p[2][3] = p[3][3] = 255;
    } else {
        for (int k = 0; k < 3; k++) { p[2][k] = (p[0][k] + p[1][k]) / 2; p[3][k] = 0; }
        p[2][3] = 255; p[3][3] = 0;
    }
    const uint32_t idx = cb[4] | cb[5] << 8 | cb[6] << 16 | (uint32_t)cb[7] << 24;
    int alpha[16] = {};
    if (fmt == 3) {
        for (int i = 0; i < 16; i++) alpha[i] = (b[i / 2] >> (i & 1) * 4 & 15) * 17;
    } else if (fmt == 5) {
        int a[8] = { b[0], b[1] };
        if (a[0] > a[1]) for (int k = 1; k < 7; k++) a[k + 1] = ((7 - k) * a[0] + k * a[1]) / 7;
        else { for (int k = 1; k < 5; k++) a[k + 1] = ((5 - k) * a[0] + k * a[1]) / 5; a[6] = 0; a[7] = 255; }
        uint64_t bits = 0;
        for (int k = 0; k < 6; k++) bits |= (uint64_t)b[2 + k] << 8 * k;
        for (int i = 0; i < 16; i++) alpha[i] = a[bits >> 3 * i & 7];
    }
    for (int i = 0; i < 16; i++) {
        const int* c = p[idx >> 2 * i & 3];
        const int A = fmt == 1 ? c[3] : alpha[i];
        out[i] = (uint32_t)c[0] | (uint32_t)c[1] << 8 | (uint32_t)c[2] << 16 | (uint32_t)A << 24;
    }
}

static int DxtFormatCode(D3DFORMAT f)
{
    if (f == D3DFMT_DXT1) return 1;
    if (f == D3DFMT_DXT2 || f == D3DFMT_DXT3) return 3;
    if (f == D3DFMT_DXT4 || f == D3DFMT_DXT5) return 5;
    if (f == D3DFMT_A8R8G8B8) return 32;
    if (f == D3DFMT_X8R8G8B8) return 24;
    return 0;
}

static IDirect3DTexture9* ProbeD3D9TextureAt(uintptr_t res, int rhiOff, int d3dOff, uintptr_t lo, uintptr_t hi)
{
    bool ok = false;
    uintptr_t rhi = ReadU32(res + rhiOff, &ok);
    if (!ok || rhi < 0x10000) return nullptr;
    uintptr_t d3d = ReadU32((uintptr_t)((intptr_t)rhi + d3dOff), &ok);
    if (!ok || d3d < 0x10000) return nullptr;
    uintptr_t vt = ReadU32(d3d, &ok);
    uintptr_t qi = (ok && vt >= lo && vt < hi) ? ReadU32(vt, &ok) : 0;
    if (!ok || qi < lo || qi >= hi) return nullptr;
    IDirect3DTexture9* t = nullptr;
    __try {
        if (FAILED(((IUnknown*)d3d)->QueryInterface(__uuidof(IDirect3DTexture9), (void**)&t))) t = nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        t = nullptr;
    }
    if (t) {
        D3DSURFACE_DESC sd = {};
        if (FAILED(t->GetLevelDesc(0, &sd)) || sd.Width < 4 || sd.Height < 4 || sd.Width > 2048 || sd.Height > 2048) {
            t->Release();
            return nullptr;
        }
    }
    return t;
}

static IDirect3DTexture9* GameD3D9Texture(uintptr_t tex2d)
{
    static int s_ro = -2;
    if (s_ro == -2 && EngineReady()) s_ro = PropOffset("Engine.Texture.Resource");
    if (s_ro <= 0 || !g_dev || !tex2d) return nullptr;
    static uintptr_t lo, hi;
    if (!lo) {
        HMODULE m = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                (LPCWSTR)*(void**)g_dev, &m) || !m)
            return nullptr;
        lo = (uintptr_t)m;
        auto nt = (IMAGE_NT_HEADERS*)(lo + ((IMAGE_DOS_HEADER*)lo)->e_lfanew);
        hi = lo + nt->OptionalHeader.SizeOfImage;
    }
    bool ok = false;
    uintptr_t res = ReadU32(tex2d + s_ro, &ok);
    if (!ok || res < 0x10000) return nullptr;

    static int s_rhiOff = -1, s_d3dOff = 0;
    if (s_rhiOff >= 0) {
        IDirect3DTexture9* t = ProbeD3D9TextureAt(res, s_rhiOff, s_d3dOff, lo, hi);
        if (t) return t;
    }
    static const int kRhiCands[] = { 0x14, 0x10, 0x18, 0x1C, 0x0C, 0x20, 0x24 };
    static const int kD3dCands[] = { -4, 0, 4, 8, 12 };
    for (int ro : kRhiCands) {
        for (int doff : kD3dCands) {
            IDirect3DTexture9* t = ProbeD3D9TextureAt(res, ro, doff, lo, hi);
            if (t) {
                if (s_rhiOff != ro || s_d3dOff != doff) {
                    s_rhiOff = ro;
                    s_d3dOff = doff;
                    Log("d3d9: UTexture2D RHI offsets res+0x%X d3d%+d (Texture.Resource +0x%X)", ro, doff, s_ro);
                }
                return t;
            }
        }
    }
    return nullptr;
}

bool GameTexturePixels(uintptr_t tex2d, std::vector<uint32_t>& rgba, int& w, int& h)
{
    IDirect3DTexture9* t = GameD3D9Texture(tex2d);
    if (!t) return false;
    D3DSURFACE_DESC d = {};
    bool done = false;
    if (SUCCEEDED(t->GetLevelDesc(0, &d)) && d.Width >= 4 && d.Height >= 4 && d.Width <= 1024 && d.Height <= 1024) {
        const int fmt = DxtFormatCode(d.Format);
        D3DLOCKED_RECT lr = {};
        if (fmt && SUCCEEDED(t->LockRect(0, &lr, nullptr, D3DLOCK_READONLY))) {
            w = (int)d.Width; h = (int)d.Height;
            rgba.assign((size_t)w * h, 0);
            const uint8_t* src = (const uint8_t*)lr.pBits;
            if (fmt <= 5) {
                const int bs = fmt == 1 ? 8 : 16;
                for (int by = 0; by < h / 4; by++) {
                    for (int bx = 0; bx < w / 4; bx++) {
                        uint32_t px[16];
                        DxtBlock(src + by * lr.Pitch + bx * bs, fmt, px);
                        for (int i = 0; i < 16; i++)
                            rgba[(size_t)(by * 4 + i / 4) * w + bx * 4 + i % 4] = px[i];
                    }
                }
            } else {
                for (int y = 0; y < h; y++) {
                    for (int x = 0; x < w; x++) {
                        uint32_t c = *(const uint32_t*)(src + y * lr.Pitch + x * 4);
                        uint32_t A = fmt == 32 ? c >> 24 : 255;
                        rgba[(size_t)y * w + x] = (c >> 16 & 255) | (c & 0xFF00) | (c & 255) << 16 | A << 24;
                    }
                }
            }
            t->UnlockRect(0);
            done = true;
        }
    }
    t->Release();
    return done;
}

static void EncodeDxtBlock(const uint32_t px[16], int fmt, uint8_t* out)
{
    auto pack565 = [](int r, int g, int b) -> uint16_t {
        return (uint16_t)(((r * 31 + 127) / 255) << 11 | ((g * 63 + 127) / 255) << 5 | ((b * 31 + 127) / 255));
    };
    auto unpack = [](unsigned c, int o[3]) {
        o[0] = (int)((c >> 11 & 31) * 255 / 31);
        o[1] = (int)((c >> 5 & 63) * 255 / 63);
        o[2] = (int)((c & 31) * 255 / 31);
    };
    if (fmt == 3) {
        for (int i = 0; i < 8; i++) {
            int a0 = (int)((px[i * 2] >> 24 & 255) * 15 + 127) / 255;
            int a1 = (int)((px[i * 2 + 1] >> 24 & 255) * 15 + 127) / 255;
            out[i] = (uint8_t)((a0 & 15) | ((a1 & 15) << 4));
        }
    } else if (fmt == 5) {
        int aMin = 255, aMax = 0;
        for (int i = 0; i < 16; i++) {
            int a = (int)(px[i] >> 24 & 255);
            if (a < aMin) aMin = a;
            if (a > aMax) aMax = a;
        }
        out[0] = (uint8_t)aMax;
        out[1] = (uint8_t)aMin;
        int pal[8] = { aMax, aMin };
        if (aMax > aMin) {
            for (int k = 1; k < 7; k++) pal[k + 1] = ((7 - k) * aMax + k * aMin) / 7;
        } else {
            for (int k = 2; k < 8; k++) pal[k] = aMax;
        }
        uint64_t bits = 0;
        if (aMax > aMin) {
            for (int i = 0; i < 16; i++) {
                int a = (int)(px[i] >> 24 & 255), best = 0, bestD = 9999;
                for (int k = 0; k < 8; k++) {
                    int d = abs(a - pal[k]);
                    if (d < bestD) { bestD = d; best = k; }
                }
                bits |= (uint64_t)best << (3 * i);
            }
        }
        for (int k = 0; k < 6; k++) out[2 + k] = (uint8_t)(bits >> (8 * k));
    }

    int mn[3] = { 255, 255, 255 }, mx[3] = { 0, 0, 0 };
    bool anyVis = false, anyAlpha = false;
    for (int i = 0; i < 16; i++) {
        int a = (int)(px[i] >> 24 & 255);
        if (fmt == 1 && a < 128) { anyAlpha = true; continue; }
        if (fmt != 1 && a < 16) continue;
        anyVis = true;
        int c[3] = { (int)(px[i] & 255), (int)(px[i] >> 8 & 255), (int)(px[i] >> 16 & 255) };
        for (int k = 0; k < 3; k++) { if (c[k] < mn[k]) mn[k] = c[k]; if (c[k] > mx[k]) mx[k] = c[k]; }
    }
    if (!anyVis) { mn[0] = mn[1] = mn[2] = mx[0] = mx[1] = mx[2] = 0; }
    uint16_t c0 = pack565(mx[0], mx[1], mx[2]), c1 = pack565(mn[0], mn[1], mn[2]);
    if (anyAlpha) {
        if (c0 > c1) { uint16_t tmp = c0; c0 = c1; c1 = tmp; }
    } else {
        if (c0 < c1) { uint16_t tmp = c0; c0 = c1; c1 = tmp; }
        else if (c0 == c1) c0 = (c0 < 0xFFFF) ? (uint16_t)(c0 + 1) : c0, c1 = (c0 == c1 && c1 > 0) ? (uint16_t)(c1 - 1) : c1;
    }
    int p[4][3];
    unpack(c0, p[0]); unpack(c1, p[1]);
    if (c0 > c1) {
        for (int k = 0; k < 3; k++) { p[2][k] = (2 * p[0][k] + p[1][k]) / 3; p[3][k] = (p[0][k] + 2 * p[1][k]) / 3; }
    } else {
        for (int k = 0; k < 3; k++) { p[2][k] = (p[0][k] + p[1][k]) / 2; p[3][k] = 0; }
    }
    const int palN = (c0 <= c1) ? 3 : 4;
    uint32_t idx = 0;
    for (int i = 0; i < 16; i++) {
        int a = (int)(px[i] >> 24 & 255);
        if (anyAlpha && a < 128) { idx |= 3u << (2 * i); continue; }
        int c[3] = { (int)(px[i] & 255), (int)(px[i] >> 8 & 255), (int)(px[i] >> 16 & 255) };
        int best = 0, bestD = 0x7FFFFFFF;
        for (int k = 0; k < palN; k++) {
            int dr = c[0] - p[k][0], dg = c[1] - p[k][1], db = c[2] - p[k][2];
            int d = dr * dr + dg * dg + db * db;
            if (d < bestD) { bestD = d; best = k; }
        }
        idx |= (uint32_t)best << (2 * i);
    }
    uint8_t* cb = (fmt == 1) ? out : out + 8;
    cb[0] = (uint8_t)(c0 & 255); cb[1] = (uint8_t)(c0 >> 8);
    cb[2] = (uint8_t)(c1 & 255); cb[3] = (uint8_t)(c1 >> 8);
    cb[4] = (uint8_t)(idx & 255); cb[5] = (uint8_t)(idx >> 8 & 255);
    cb[6] = (uint8_t)(idx >> 16 & 255); cb[7] = (uint8_t)(idx >> 24 & 255);
}

static bool WriteTextureAllMips(IDirect3DTexture9* dst, int fmt, int levels, const uint32_t* rgba, int w, int h)
{
    std::vector<uint32_t> cur(rgba, rgba + (size_t)w * h), nxt;
    int mw = w, mh = h;
    for (int lvl = 0; lvl < levels; lvl++) {
        D3DLOCKED_RECT lr = {};
        if (FAILED(dst->LockRect((UINT)lvl, &lr, nullptr, 0))) return false;
        uint8_t* pBits = (uint8_t*)lr.pBits;
        if (fmt <= 5) {
            const int bs = fmt == 1 ? 8 : 16;
            const int bw = (mw + 3) / 4, bh = (mh + 3) / 4;
            for (int by = 0; by < bh; by++) {
                for (int bx = 0; bx < bw; bx++) {
                    uint32_t px[16];
                    for (int i = 0; i < 16; i++) {
                        int sx = bx * 4 + (i % 4), sy = by * 4 + (i / 4);
                        if (sx >= mw) sx = mw - 1;
                        if (sy >= mh) sy = mh - 1;
                        px[i] = cur[(size_t)sy * mw + sx];
                    }
                    EncodeDxtBlock(px, fmt, pBits + by * lr.Pitch + bx * bs);
                }
            }
        } else {
            for (int y = 0; y < mh; y++) {
                uint32_t* row = (uint32_t*)(pBits + y * lr.Pitch);
                for (int x = 0; x < mw; x++) {
                    uint32_t c = cur[(size_t)y * mw + x];
                    uint32_t R = c & 255, G = (c >> 8) & 255, B = (c >> 16) & 255, A = fmt == 32 ? (c >> 24 & 255) : 255;
                    row[x] = B | (G << 8) | (R << 16) | (A << 24);
                }
            }
        }
        dst->UnlockRect((UINT)lvl);
        if (lvl + 1 >= levels) break;
        int nw = mw > 1 ? mw / 2 : 1, nh = mh > 1 ? mh / 2 : 1;
        nxt.assign((size_t)nw * nh, 0);
        for (int y = 0; y < nh; y++) {
            int y0 = y * 2, y1 = (y0 + 1 < mh) ? y0 + 1 : y0;
            for (int x = 0; x < nw; x++) {
                int x0 = x * 2, x1 = (x0 + 1 < mw) ? x0 + 1 : x0;
                uint32_t p00 = cur[(size_t)y0 * mw + x0], p10 = cur[(size_t)y0 * mw + x1];
                uint32_t p01 = cur[(size_t)y1 * mw + x0], p11 = cur[(size_t)y1 * mw + x1];
                uint32_t r = ((p00 & 255) + (p10 & 255) + (p01 & 255) + (p11 & 255) + 2) >> 2;
                uint32_t g = (((p00 >> 8) & 255) + ((p10 >> 8) & 255) + ((p01 >> 8) & 255) + ((p11 >> 8) & 255) + 2) >> 2;
                uint32_t b = (((p00 >> 16) & 255) + ((p10 >> 16) & 255) + ((p01 >> 16) & 255) + ((p11 >> 16) & 255) + 2) >> 2;
                uint32_t a = (((p00 >> 24) & 255) + ((p10 >> 24) & 255) + ((p01 >> 24) & 255) + ((p11 >> 24) & 255) + 2) >> 2;
                nxt[(size_t)y * nw + x] = r | (g << 8) | (b << 16) | (a << 24);
            }
        }
        cur.swap(nxt);
        mw = nw; mh = nh;
    }
    return true;
}

static bool SafeTexDescAndLevels(IDirect3DTexture9* t, D3DSURFACE_DESC& d, int& levels)
{
    __try {
        if (FAILED(t->GetLevelDesc(0, &d))) return false;
        levels = (int)t->GetLevelCount();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool SafeCreateAndUpdateSysTex(IDirect3DTexture9* t, const D3DSURFACE_DESC& d, int fmt, int levels,
                                      const uint32_t* rgba, int w, int h)
{
    IDirect3DTexture9* sys = nullptr;
    bool ok = false;
    __try {
        if (SUCCEEDED(g_dev->CreateTexture(d.Width, d.Height, (UINT)levels, 0, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) && sys) {
            if (WriteTextureAllMips(sys, fmt, levels, rgba, w, h) && SUCCEEDED(g_dev->UpdateTexture(sys, t)))
                ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    if (sys) {
        __try { sys->Release(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return ok;
}

static void SafeReleaseTex9(IDirect3DTexture9* t)
{
    if (!t) return;
    __try { t->Release(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

bool GameTextureWriteRGBA(uintptr_t tex2d, const uint32_t* rgba, int w, int h)
{
    if (!rgba || w <= 0 || h <= 0) return false;
    IDirect3DTexture9* t = GameD3D9Texture(tex2d);
    if (!t) return false;
    D3DSURFACE_DESC d = {};
    bool done = false;
    int levels = 0;
    if (SafeTexDescAndLevels(t, d, levels) && (int)d.Width == w && (int)d.Height == h) {
        const int fmt = DxtFormatCode(d.Format);
        if (fmt && levels > 0) {
            if (d.Pool == D3DPOOL_MANAGED || d.Pool == D3DPOOL_SYSTEMMEM) {
                __try {
                    done = WriteTextureAllMips(t, fmt, levels, rgba, w, h);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                    done = false;
                }
            } else {
                done = SafeCreateAndUpdateSysTex(t, d, fmt, levels, rgba, w, h);
            }
        }
    }
    SafeReleaseTex9(t);
    return done;
}

// DllMain: D3D9.dll (dgVoodoo) is a static import of the game, so it is already loaded.
void D3D9ModesInstall()
{
    MH_Initialize();
    if (MH_CreateHookApi(L"d3d9", "Direct3DCreate9", (void*)HookCreate9, (void**)&g_origCreate9) == MH_OK)
        MH_EnableHook(MH_ALL_HOOKS);
}
