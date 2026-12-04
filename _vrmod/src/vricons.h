#pragma once
// Procedural 2x-supersampled SDF vector VR gesture & controller icon renderer for TWFC-VR.
// Produces crisp, high-contrast Cybertronian tactical icons (premultiplied RGBA/BGRA) for
// floating prompt gesture badges and wrist-watch tiles.
#include <stdint.h>
#include <math.h>
#include <vector>
#include <algorithm>
#include <windows.h>
#include "vr_kenney_atlas.h"

enum VRIconKind {
    kVRIcoNone = -1,
    kVRIcoButtonA = 0,
    kVRIcoSwing,
    kVRIcoGripX,
    kVRIcoWeaponArc,
    kVRIcoChestTransform,
    kVRIcoDashSprint,
    kVRIcoAimScopeLT,
    kVRIcoBoostSteerLT,
    kVRIcoTriggerFireRT,
    kVRIcoAbilityRB,
    kVRIcoAbilityLB,
    kVRIcoBeltGrenade,
    kVRIcoStickCrouch,
    kVRIcoTurretSteer,
    kVRIcoWristWatch,
    kVRIcoStickMove,
    kVRIcoStickTurn,
    kVRIcoTurretSteerL,
    kVRIcoTurretSteerR,
    kVRIcoMenuStart,
    kVRIcoMenuBack,
    kVRIcoLaserStore,
    kVRIcoCount
};

namespace vricon {

struct RGB { float r, g, b; };

inline float Clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
inline float Smoothstep(float e0, float e1, float x) {
    float t = Clamp01((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}

inline float SdCircle(float x, float y, float cx, float cy, float r) {
    float dx = x - cx, dy = y - cy;
    return sqrtf(dx * dx + dy * dy) - r;
}

inline float SdBox(float x, float y, float cx, float cy, float hx, float hy, float rad = 0.0f) {
    float dx = fabsf(x - cx) - (hx - rad);
    float dy = fabsf(y - cy) - (hy - rad);
    float qx = dx > 0.0f ? dx : 0.0f, qy = dy > 0.0f ? dy : 0.0f;
    return sqrtf(qx * qx + qy * qy) + fminf(fmaxf(dx, dy), 0.0f) - rad;
}

inline float SdSeg(float x, float y, float ax, float ay, float bx, float by, float r) {
    float pax = x - ax, pay = y - ay, bax = bx - ax, bay = by - ay;
    float denom = bax * bax + bay * bay;
    float h = denom > 1e-6f ? Clamp01((pax * bax + pay * bay) / denom) : 0.0f;
    float dx = pax - bax * h, dy = pay - bay * h;
    return sqrtf(dx * dx + dy * dy) - r;
}

inline float SdArc(float x, float y, float cx, float cy, float rad, float a0, float a1, float r0, float r1) {
    float dx = x - cx, dy = y - cy;
    float ang = atan2f(dy, dx);
    float mid = 0.5f * (a0 + a1);
    float half = 0.5f * (a1 - a0);
    float dAng = ang - mid;
    while (dAng > 3.14159265f) dAng -= 6.2831853f;
    while (dAng < -3.14159265f) dAng += 6.2831853f;
    float clamped = dAng < -half ? -half : (dAng > half ? half : dAng);
    float t = half > 1e-4f ? (clamped + half) / (2.0f * half) : 0.5f;
    float ca = mid + clamped;
    float px = cx + cosf(ca) * rad, py = cy + sinf(ca) * rad;
    float d = sqrtf((x - px) * (x - px) + (y - py) * (y - py));
    return d - (r0 + (r1 - r0) * t);
}

inline float SdTri(float px, float py, float ax, float ay, float bx, float by, float cx, float cy) {
    auto edge = [&](float x0, float y0, float x1, float y1, float& s) {
        float ex = x1 - x0, ey = y1 - y0;
        float wx = px - x0, wy = py - y0;
        float denom = ex * ex + ey * ey;
        float h = denom > 1e-6f ? Clamp01((wx * ex + wy * ey) / denom) : 0.0f;
        float dx = wx - ex * h, dy = wy - ey * h;
        s = ex * wy - ey * wx;
        return dx * dx + dy * dy;
    };
    float s0, s1, s2;
    float d0 = edge(ax, ay, bx, by, s0);
    float d1 = edge(bx, by, cx, cy, s1);
    float d2 = edge(cx, cy, ax, ay, s2);
    float d = sqrtf(fminf(d0, fminf(d1, d2)));
    float sign = ((s0 >= 0 && s1 >= 0 && s2 >= 0) || (s0 <= 0 && s1 <= 0 && s2 <= 0)) ? -1.0f : 1.0f;
    return sign * d;
}

inline float SdArrowHead(float x, float y, float tx, float ty, float dx, float dy, float len, float halfW) {
    float l = sqrtf(dx * dx + dy * dy);
    if (l < 1e-5f) return 10.0f;
    dx /= l; dy /= l;
    float nx = -dy, ny = dx;
    float bx = tx - dx * len, by = ty - dy * len;
    return SdTri(x, y, tx, ty, bx + nx * halfW, by + ny * halfW, bx - nx * halfW, by - ny * halfW);
}

inline float SdChevron(float x, float y, float tx, float ty, float dx, float dy, float arm, float thick) {
    float l = sqrtf(dx * dx + dy * dy);
    if (l < 1e-5f) return 10.0f;
    dx /= l; dy /= l;
    float nx = -dy, ny = dx;
    float ax = tx - dx * arm + nx * arm * 0.85f, ay = ty - dy * arm + ny * arm * 0.85f;
    float bx = tx - dx * arm - nx * arm * 0.85f, by = ty - dy * arm - ny * arm * 0.85f;
    return fminf(SdSeg(x, y, tx, ty, ax, ay, thick), SdSeg(x, y, tx, ty, bx, by, thick));
}

inline float SdHexFlat(float x, float y, float r) {
    const float kx = -0.8660254f, ky = 0.5f, kz = 0.5773503f;
    float ax = fabsf(x), ay = fabsf(y);
    float d = 2.0f * fminf(kx * ax + ky * ay, 0.0f);
    ax -= d * kx; ay -= d * ky;
    ax -= fmaxf(-kz * r, fminf(kz * r, ax));
    ay -= r;
    float len = sqrtf(ax * ax + ay * ay);
    return ay < 0.0f ? -len : len;
}

inline void EvalIconSDF(VRIconKind kind, float u, float v, float& dMain, float& dAccent) {
    dMain = 10.0f;
    dAccent = 10.0f;
    switch (kind) {
    case kVRIcoButtonA:
        dMain = SdChevron(u, v, 0.0f, -0.58f, 0.0f, -1.0f, 0.42f, 0.095f);
        dAccent = SdChevron(u, v, 0.0f, -0.14f, 0.0f, -1.0f, 0.30f, 0.065f);
        dAccent = fminf(dAccent, SdSeg(u, v, -0.34f, 0.46f, 0.34f, 0.46f, 0.055f));
        break;
    case kVRIcoSwing:
        dAccent = SdArc(u, v, -0.05f, 0.35f, 0.72f, -2.55f, -0.58f, 0.025f, 0.145f);
        dAccent = fminf(dAccent, SdArc(u, v, -0.05f, 0.35f, 0.46f, -2.40f, -0.78f, 0.015f, 0.065f));
        dMain = SdArrowHead(u, v, 0.68f, -0.02f, 0.65f, 0.72f, 0.36f, 0.24f);
        dMain = fminf(dMain, SdBox(u, v, 0.25f, -0.30f, 0.20f, 0.16f, 0.08f));
        break;
    case kVRIcoGripX:
        dMain = SdBox(u, v, 0.0f, 0.04f, 0.15f, 0.44f, 0.09f);
        dMain = fminf(dMain, fabsf(SdCircle(u, v, 0.0f, -0.40f, 0.23f)) - 0.055f);
        dAccent = SdArrowHead(u, v, -0.28f, 0.06f, 1.0f, 0.0f, 0.28f, 0.20f);
        dAccent = fminf(dAccent, SdArrowHead(u, v, 0.28f, 0.06f, -1.0f, 0.0f, 0.28f, 0.20f));
        break;
    case kVRIcoWeaponArc:
        dAccent = SdArc(u, v, 0.0f, 0.56f, 0.78f, -2.42f, -1.90f, 0.085f, 0.085f);
        dMain   = SdArc(u, v, 0.0f, 0.56f, 0.78f, -1.80f, -1.34f, 0.105f, 0.105f);
        dAccent = fminf(dAccent, SdArc(u, v, 0.0f, 0.56f, 0.78f, -1.24f, -0.72f, 0.085f, 0.085f));
        dMain = fminf(dMain, SdCircle(u, v, 0.0f, 0.36f, 0.13f));
        break;
    case kVRIcoChestTransform:
        dMain = SdBox(u * 0.7071f - v * 0.7071f, u * 0.7071f + v * 0.7071f, 0.0f, 0.0f, 0.17f, 0.17f, 0.03f);
        dAccent = SdSeg(u, v, -0.26f, 0.0f, -0.58f, 0.0f, 0.075f);
        dAccent = fminf(dAccent, SdSeg(u, v, 0.26f, 0.0f, 0.58f, 0.0f, 0.075f));
        dMain = fminf(dMain, SdArrowHead(u, v, -0.86f, 0.0f, -1.0f, 0.0f, 0.34f, 0.28f));
        dMain = fminf(dMain, SdArrowHead(u, v, 0.86f, 0.0f, 1.0f, 0.0f, 0.34f, 0.28f));
        break;
    case kVRIcoDashSprint:
        dAccent = SdChevron(u, v, -0.26f, 0.0f, 1.0f, 0.0f, 0.38f, 0.075f);
        dMain   = SdChevron(u, v,  0.18f, 0.0f, 1.0f, 0.0f, 0.42f, 0.085f);
        dMain   = fminf(dMain, SdChevron(u, v, 0.62f, 0.0f, 1.0f, 0.0f, 0.42f, 0.09f));
        break;
    case kVRIcoAimScopeLT:
        dMain = fabsf(SdCircle(u, v, 0.0f, 0.0f, 0.48f)) - 0.055f;
        dAccent = SdCircle(u, v, 0.0f, 0.0f, 0.10f);
        dMain = fminf(dMain, SdSeg(u, v, -0.78f, 0.0f, -0.34f, 0.0f, 0.055f));
        dMain = fminf(dMain, SdSeg(u, v,  0.34f, 0.0f,  0.78f, 0.0f, 0.055f));
        dMain = fminf(dMain, SdSeg(u, v,  0.0f, -0.78f, 0.0f, -0.34f, 0.055f));
        dMain = fminf(dMain, SdSeg(u, v,  0.0f,  0.34f, 0.0f,  0.78f, 0.055f));
        break;
    case kVRIcoBoostSteerLT:
        dMain = SdChevron(u, v, 0.0f, -0.58f, 0.0f, -1.0f, 0.42f, 0.09f);
        dMain = fminf(dMain, SdChevron(u, v, 0.0f, -0.10f, 0.0f, -1.0f, 0.42f, 0.085f));
        dAccent = SdArc(u, v, 0.0f, 0.15f, 0.64f, -2.75f, -0.39f, 0.04f, 0.04f);
        break;
    case kVRIcoTriggerFireRT:
        dMain = SdBox(u, v, -0.22f, -0.22f, 0.34f, 0.16f, 0.07f);
        dMain = fminf(dMain, SdArc(u, v, -0.32f, 0.14f, 0.30f, -0.75f, 1.25f, 0.085f, 0.07f));
        dAccent = SdSeg(u, v, 0.28f, -0.22f, 0.78f, -0.22f, 0.055f);
        dAccent = fminf(dAccent, SdSeg(u, v, 0.42f, -0.48f, 0.72f, -0.62f, 0.045f));
        dAccent = fminf(dAccent, SdSeg(u, v, 0.42f,  0.04f, 0.72f,  0.18f, 0.045f));
        break;
    case kVRIcoAbilityRB:
        dMain = SdTri(u, v, 0.0f, -0.68f, -0.18f, 0.0f, 0.18f, 0.0f);
        dMain = fminf(dMain, SdTri(u, v, 0.0f,  0.68f, -0.18f, 0.0f, 0.18f, 0.0f));
        dMain = fminf(dMain, SdTri(u, v, -0.68f, 0.0f, 0.0f, -0.18f, 0.0f, 0.18f));
        dMain = fminf(dMain, SdTri(u, v,  0.68f, 0.0f, 0.0f, -0.18f, 0.0f, 0.18f));
        dAccent = fabsf(SdCircle(u, v, 0.0f, 0.0f, 0.46f)) - 0.045f;
        break;
    case kVRIcoAbilityLB: {
        float hOut = SdHexFlat(u, v, 0.58f);
        float hIn  = SdHexFlat(u, v, 0.32f);
        dMain = fabsf(hOut) - 0.07f;
        dAccent = fminf(fabsf(hIn) - 0.045f, SdCircle(u, v, 0.0f, 0.0f, 0.16f));
        break;
    }
    case kVRIcoBeltGrenade:
        dMain = SdCircle(u, v, 0.0f, 0.10f, 0.42f);
        dAccent = SdBox(u, v, 0.0f, -0.42f, 0.14f, 0.14f, 0.03f);
        dAccent = fminf(dAccent, fabsf(SdCircle(u, v, 0.24f, -0.44f, 0.14f)) - 0.045f);
        break;
    case kVRIcoStickCrouch:
        dMain = SdChevron(u, v, 0.0f, 0.56f, 0.0f, 1.0f, 0.42f, 0.095f);
        dAccent = SdChevron(u, v, 0.0f, 0.12f, 0.0f, 1.0f, 0.30f, 0.065f);
        dAccent = fminf(dAccent, SdCircle(u, v, 0.0f, -0.44f, 0.18f));
        break;
    case kVRIcoTurretSteer:
        dMain = fabsf(SdCircle(u, v, 0.0f, 0.0f, 0.52f)) - 0.07f;
        dAccent = SdSeg(u, v, -0.52f, 0.0f, 0.52f, 0.0f, 0.065f);
        dAccent = fminf(dAccent, SdSeg(u, v, 0.0f, 0.0f, 0.0f, 0.52f, 0.065f));
        break;
    case kVRIcoWristWatch:
        dAccent = SdBox(u, v, 0.0f, 0.0f, 0.76f, 0.22f, 0.08f);
        dMain = fabsf(SdCircle(u, v, 0.0f, 0.0f, 0.44f)) - 0.075f;
        dMain = fminf(dMain, SdSeg(u, v, 0.0f, 0.0f, 0.0f, -0.26f, 0.055f));
        dMain = fminf(dMain, SdSeg(u, v, 0.0f, 0.0f, 0.22f, 0.08f, 0.055f));
        break;
    case kVRIcoStickMove:
        dMain = SdCircle(u, v, 0.0f, 0.0f, 0.26f);
        dAccent = fabsf(SdCircle(u, v, 0.0f, 0.0f, 0.40f)) - 0.04f;
        dMain = fminf(dMain, SdArrowHead(u, v,  0.0f, -0.78f,  0.0f, -1.0f, 0.22f, 0.18f));
        dMain = fminf(dMain, SdArrowHead(u, v,  0.0f,  0.78f,  0.0f,  1.0f, 0.22f, 0.18f));
        dMain = fminf(dMain, SdArrowHead(u, v, -0.78f,  0.0f, -1.0f,  0.0f, 0.22f, 0.18f));
        dMain = fminf(dMain, SdArrowHead(u, v,  0.78f,  0.0f,  1.0f,  0.0f, 0.22f, 0.18f));
        break;
    case kVRIcoStickTurn:
        dMain = SdCircle(u, v, 0.0f, 0.0f, 0.24f);
        dMain = fminf(dMain, SdArrowHead(u, v, -0.78f, 0.0f, -1.0f, 0.0f, 0.28f, 0.22f));
        dMain = fminf(dMain, SdArrowHead(u, v,  0.78f, 0.0f,  1.0f, 0.0f, 0.28f, 0.22f));
        dAccent = SdArrowHead(u, v, 0.0f, 0.72f, 0.0f, 1.0f, 0.20f, 0.16f);
        dAccent = fminf(dAccent, SdArrowHead(u, v, 0.0f, -0.72f, 0.0f, -1.0f, 0.20f, 0.16f));
        break;
    case kVRIcoTurretSteerL:
        dMain = SdChevron(u, v, -0.62f, 0.0f, -1.0f, 0.0f, 0.42f, 0.095f);
        dAccent = SdChevron(u, v, -0.14f, 0.0f, -1.0f, 0.0f, 0.40f, 0.08f);
        dMain = fminf(dMain, SdCircle(u, v, 0.46f, 0.0f, 0.18f));
        break;
    case kVRIcoTurretSteerR:
        dMain = SdChevron(u, v, 0.62f, 0.0f, 1.0f, 0.0f, 0.42f, 0.095f);
        dAccent = SdChevron(u, v, 0.14f, 0.0f, 1.0f, 0.0f, 0.40f, 0.08f);
        dMain = fminf(dMain, SdCircle(u, v, -0.46f, 0.0f, 0.18f));
        break;
    case kVRIcoMenuStart:
        dMain = SdSeg(u, v, -0.46f, -0.34f, 0.46f, -0.34f, 0.085f);
        dMain = fminf(dMain, SdSeg(u, v, -0.46f,  0.00f, 0.46f,  0.00f, 0.085f));
        dMain = fminf(dMain, SdSeg(u, v, -0.46f,  0.34f, 0.46f,  0.34f, 0.085f));
        break;
    case kVRIcoMenuBack:
        dMain = fabsf(SdCircle(u, v, 0.0f, 0.0f, 0.30f)) - 0.065f;
        dAccent = SdCircle(u, v, 0.0f, 0.0f, 0.11f);
        dAccent = fminf(dAccent, SdArc(u, v, 0.0f,  0.55f, 0.78f, -2.28f, -0.86f, 0.055f, 0.055f));
        dAccent = fminf(dAccent, SdArc(u, v, 0.0f, -0.55f, 0.78f,  0.86f,  2.28f, 0.055f, 0.055f));
        break;
    case kVRIcoLaserStore:
        dMain = SdBox(u, v, 0.24f, -0.18f, 0.36f, 0.24f, 0.07f);
        dAccent = SdSeg(u, v, -0.74f, 0.64f, 0.18f, -0.14f, 0.055f);
        dMain = fminf(dMain, SdCircle(u, v, 0.18f, -0.14f, 0.12f));
        break;
    default:
        break;
    }
}

inline RGB AccentFor(VRIconKind kind) {
    switch (kind) {
    case kVRIcoSwing:
    case kVRIcoAbilityRB:
    case kVRIcoBeltGrenade:
    case kVRIcoTriggerFireRT:
        return { 1.0f, 0.62f, 0.16f };   // Energon amber/orange
    case kVRIcoButtonA:
    case kVRIcoChestTransform:
    case kVRIcoDashSprint:
    case kVRIcoBoostSteerLT:
        return { 0.30f, 0.92f, 0.68f };  // Cybertronian emerald/mint
    case kVRIcoMenuStart:
    case kVRIcoMenuBack:
        return { 0.86f, 0.94f, 1.0f };   // Cool white-cyan
    default:
        return { 0.24f, 0.84f, 1.0f };   // Cybertronian cyan
    }
}

// Render 2x2-supersampled SDF Cybertronian VR button texture into straight RGBA (R=low byte, A=high byte).
// For h >= 48 (64x64): icon in upper 66% + crisp localized label in bottom 30%.
// For h < 48 (32x32): full-bleed vector pictogram + compact badge (1-3 chars) with dark halo.
inline bool RenderVRIconRGBA(int w, int h, VRIconKind kind, const wchar_t* labelLarge, const wchar_t* labelSmall,
                             std::vector<uint32_t>& out) {
    if (w < 16 || h < 16 || w > 512 || h > 512) return false;
    out.assign((size_t)w * h, 0);
    const RGB acc0 = AccentFor(kind);
    const float ar0 = acc0.r * 255.0f, ag0 = acc0.g * 255.0f, ab0 = acc0.b * 255.0f;
    const bool large = (h >= 48);
    const wchar_t* txt = large ? labelLarge : labelSmall;
    const bool hasTxt = txt && *txt;

    const float fw = (float)w, fh = (float)h;
    const float icoCy = (large && hasTxt) ? (fh * 0.39f) : (fh * 0.50f);
    const float icoScale = (large && hasTxt) ? (fminf(fw, fh) * 0.30f) : (fminf(fw, fh) * 0.37f);

    const float pad = fminf(fw, fh) * 0.055f;
    const float bx = fw * 0.5f - pad, by = fh * 0.5f - pad;
    const float rad = fminf(bx, by) * 0.34f;
    const float rim = fmaxf(1.6f, fminf(fw, fh) * 0.048f);

    static const float kOff[4][2] = { { 0.25f, 0.25f }, { 0.75f, 0.25f }, { 0.25f, 0.75f }, { 0.75f, 0.75f } };
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float sr = 0.0f, sg = 0.0f, sb = 0.0f, sa = 0.0f, covSum = 0.0f;
            for (int s = 0; s < 4; s++) {
                const float px = (float)x + kOff[s][0];
                const float py = (float)y + kOff[s][1];
                float dx = fabsf(px - fw * 0.5f) - (bx - rad);
                float dy = fabsf(py - fh * 0.5f) - (by - rad);
                float qx = dx > 0.0f ? dx : 0.0f, qy = dy > 0.0f ? dy : 0.0f;
                float dPlate = sqrtf(qx * qx + qy * qy) + fminf(fmaxf(dx, dy), 0.0f) - rad;
                float plateCov = Clamp01(0.55f - dPlate);
                if (plateCov <= 0.001f) continue;

                float gy = Clamp01(py / fh);
                float r = 10.0f + 10.0f * (1.0f - gy);
                float g = 22.0f + 16.0f * (1.0f - gy);
                float b = 38.0f + 22.0f * (1.0f - gy);
                float a = 232.0f;

                float edge = Clamp01(1.0f - fabsf(dPlate + rim * 0.55f) / (rim * 0.85f));
                float innerGlow = Clamp01(1.0f + dPlate / (rim * 3.0f)) * 0.22f;
                float rimMix = Clamp01(edge + innerGlow);
                r += (ar0 - r) * rimMix;
                g += (ag0 - g) * rimMix;
                b += (ab0 - b) * rimMix;
                a = fmaxf(a, 255.0f * edge);

                float u = (px - fw * 0.5f) / icoScale;
                float v = (py - icoCy) / icoScale;
                float dMain = 10.0f, dAcc = 10.0f;
                EvalIconSDF(kind, u, v, dMain, dAcc);
                float pixUnit = 1.0f / icoScale;

                float dMin = fminf(dMain, dAcc);
                if (dMin < 0.35f) {
                    float glow = expf(-fmaxf(dMin, 0.0f) * 6.5f) * 0.42f;
                    r = fminf(255.0f, r + ar0 * glow);
                    g = fminf(255.0f, g + ag0 * glow);
                    b = fminf(255.0f, b + ab0 * glow);
                }

                float accCov = Clamp01((0.55f * pixUnit - dAcc) / (1.1f * pixUnit));
                if (accCov > 0.0f) {
                    float ar = ar0 * 0.88f + 30.0f, ag = ag0 * 0.88f + 30.0f, ab = ab0 * 0.88f + 30.0f;
                    r = r * (1.0f - accCov) + fminf(255.0f, ar) * accCov;
                    g = g * (1.0f - accCov) + fminf(255.0f, ag) * accCov;
                    b = b * (1.0f - accCov) + fminf(255.0f, ab) * accCov;
                    a = fmaxf(a, 255.0f * accCov);
                }

                float mainCov = Clamp01((0.55f * pixUnit - dMain) / (1.1f * pixUnit));
                if (mainCov > 0.0f) {
                    float mr = 236.0f + ar0 * 0.07f, mg = 244.0f + ag0 * 0.04f, mb = 250.0f + ab0 * 0.02f;
                    r = r * (1.0f - mainCov) + fminf(255.0f, mr) * mainCov;
                    g = g * (1.0f - mainCov) + fminf(255.0f, mg) * mainCov;
                    b = b * (1.0f - mainCov) + fminf(255.0f, mb) * mainCov;
                    a = fmaxf(a, 255.0f * mainCov);
                }

                sr += r * plateCov;
                sg += g * plateCov;
                sb += b * plateCov;
                sa += a * plateCov;
                covSum += plateCov;
            }
            if (covSum > 0.004f) {
                int ri = (int)fminf(255.0f, fmaxf(0.0f, sr / covSum));
                int gi = (int)fminf(255.0f, fmaxf(0.0f, sg / covSum));
                int bi = (int)fminf(255.0f, fmaxf(0.0f, sb / covSum));
                int ai = (int)fminf(255.0f, fmaxf(0.0f, sa * 0.25f));
                out[(size_t)y * w + x] = (uint32_t)ri | ((uint32_t)gi << 8) | ((uint32_t)bi << 16) | ((uint32_t)ai << 24);
            }
        }
    }

    if (hasTxt) {
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HDC hdc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = hdc ? CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
        if (bmp && bits) {
            HGDIOBJ oldB = SelectObject(hdc, bmp);
            memset(bits, 0, (size_t)w * h * 4);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, RGB(255, 255, 255));
            const int len = (int)wcslen(txt);
            int fontPx = large ? (len <= 3 ? (int)(fh * 0.26f) : len <= 4 ? (int)(fh * 0.23f) : len <= 5 ? (int)(fh * 0.20f) : len <= 6 ? (int)(fh * 0.18f) : len <= 7 ? (int)(fh * 0.16f) : (int)(fh * 0.145f))
                               : (len <= 2 ? (int)(fh * 0.40f) : (int)(fh * 0.31f));
            int weight = (large && len >= 6) ? FW_BOLD : FW_HEAVY;
            HFONT fnt = CreateFontW(-fontPx, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                    DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
            HGDIOBJ oldF = fnt ? SelectObject(hdc, fnt) : nullptr;
            RECT rc = large ? RECT{ 4, (int)(fh * 0.65f), w - 4, (int)(fh * 0.93f) }
                            : RECT{ 1, (int)(fh * 0.50f), w - 1, h - 1 };
            DrawTextW(hdc, txt, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            if (oldF) SelectObject(hdc, oldF);
            if (fnt) DeleteObject(fnt);
            GdiFlush();
            const uint32_t* mask = (const uint32_t*)bits;
            if (!large) {
                for (int y = rc.top; y < h; y++) {
                    for (int x = 0; x < w; x++) {
                        int maxN = 0;
                        for (int oy = -1; oy <= 1; oy++) {
                            int ny = y + oy; if (ny < 0 || ny >= h) continue;
                            for (int ox = -1; ox <= 1; ox++) {
                                int nx = x + ox; if (nx < 0 || nx >= w) continue;
                                int l = (int)(mask[ny * w + nx] & 255);
                                if (l > maxN) maxN = l;
                            }
                        }
                        if (maxN > 24) {
                            float dk = ((float)maxN / 255.0f) * 0.78f;
                            uint32_t dst = out[(size_t)y * w + x];
                            int r = (int)((dst & 255) * (1.0f - dk) + 6.0f * dk);
                            int g = (int)(((dst >> 8) & 255) * (1.0f - dk) + 12.0f * dk);
                            int b = (int)(((dst >> 16) & 255) * (1.0f - dk) + 22.0f * dk);
                            int a = (int)fmaxf((float)((dst >> 24) & 255), 240.0f * dk);
                            out[(size_t)y * w + x] = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
                        }
                    }
                }
            }
            for (int i = 0; i < w * h; i++) {
                uint32_t m = mask[i];
                int lum = (int)fmaxf((float)(m & 255), fmaxf((float)((m >> 8) & 255), (float)((m >> 16) & 255)));
                if (lum > 10) {
                    float k = (float)lum / 255.0f;
                    uint32_t dst = out[i];
                    int r = (int)((dst & 255) * (1.0f - k) + 250.0f * k);
                    int g = (int)(((dst >> 8) & 255) * (1.0f - k) + 253.0f * k);
                    int b = (int)(((dst >> 16) & 255) * (1.0f - k) + 255.0f * k);
                    int a = (int)fmaxf((float)((dst >> 24) & 255), 255.0f * k);
                    out[i] = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
                }
            }
            SelectObject(hdc, oldB);
            DeleteObject(bmp);
        }
        if (hdc) DeleteDC(hdc);
    }
    return true;
}

// Renders a crisp hexagonal Cybertronian gesture badge (S x S premultiplied RGBA/BGRA)
inline void RenderBadge(VRIconKind kind, int S, bool rgba, std::vector<uint32_t>& out) {
    out.assign((size_t)S * S, 0);
    if (kind <= kVRIcoNone || kind >= kVRIcoCount) return;
    const RGB ac = AccentFor(kind);
    auto cl = [](float v) -> uint32_t { return v <= 0.0f ? 0u : v >= 255.0f ? 255u : (uint32_t)v; };
    for (int y = 0; y < S; ++y) {
        const float vy = ((y + 0.5f) / (float)S) * 2.0f - 1.0f;
        for (int x = 0; x < S; ++x) {
            const float ux = ((x + 0.5f) / (float)S) * 2.0f - 1.0f;
            float hex = SdHexFlat(ux, vy, 0.80f);
            if (hex > 0.18f) continue;
            float r = 0, g = 0, b = 0, a = 0;
            if (hex < 0.0f) {
                float glow = expf(hex * 4.5f) * 0.30f;
                r = 0.04f + ac.r * (0.10f + glow);
                g = 0.07f + ac.g * (0.10f + glow);
                b = 0.11f + ac.b * (0.10f + glow);
                a = 0.84f;
            }
            float rim = Clamp01(1.0f - fabsf(hex + 0.02f) / 0.055f);
            float bloom = hex >= 0.0f ? expf(-hex * 16.0f) * 0.55f : 0.0f;
            if (rim > 0.01f) {
                r = r * (1.0f - rim) + (ac.r * 0.65f + 0.35f) * rim;
                g = g * (1.0f - rim) + (ac.g * 0.65f + 0.35f) * rim;
                b = b * (1.0f - rim) + (ac.b * 0.65f + 0.35f) * rim;
                a = fmaxf(a, rim * 0.98f);
            } else if (bloom > 0.01f) {
                r = ac.r; g = ac.g; b = ac.b; a = bloom;
            }
            if (hex < -0.02f) {
                float dM = 10.0f, dA = 10.0f;
                EvalIconSDF(kind, ux * 1.48f, vy * 1.48f, dM, dA);
                float ia = Clamp01(0.5f - dA * 18.0f);
                float im = Clamp01(0.5f - dM * 18.0f);
                if (ia > 0.01f) {
                    r = r * (1.0f - ia) + ac.r * ia;
                    g = g * (1.0f - ia) + ac.g * ia;
                    b = b * (1.0f - ia) + ac.b * ia;
                    a = fmaxf(a, ia);
                }
                if (im > 0.01f) {
                    r = r * (1.0f - im) + 0.96f * im;
                    g = g * (1.0f - im) + 0.99f * im;
                    b = b * (1.0f - im) + 1.00f * im;
                    a = fmaxf(a, im);
                }
            }
            if (a > 0.01f) {
                uint32_t R = cl(r * a * 255.0f), G = cl(g * a * 255.0f), B = cl(b * a * 255.0f), A = cl(a * 255.0f);
                out[(size_t)y * S + x] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | (A << 24);
            }
        }
    }
}

// Draws a crisp tiny 5x7 'L' or 'R' pill badge in the top corner (for Valve Index L/R A&B and WMR L/R pads).
inline void DrawCornerHandTag(uint32_t* buf, int W, int H, int ox, int oy, int iconSize, char handTag, bool premul, bool rgba)
{
    if (handTag != 'L' && handTag != 'R') return;
    static const uint8_t kGlyphL[7] = { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F };
    static const uint8_t kGlyphR[7] = { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 };
    const uint8_t* g = (handTag == 'L') ? kGlyphL : kGlyphR;
    const int sc = (iconSize >= 64) ? 2 : 1;
    const int pw = 5 * sc + 4 * sc;
    const int ph = 7 * sc + 4 * sc;
    const int px0 = (handTag == 'L') ? (ox + 1) : (ox + iconSize - pw - 1);
    const int py0 = oy + 1;
    const float br = (handTag == 'L') ? 0.12f : 0.92f;
    const float bg = (handTag == 'L') ? 0.72f : 0.56f;
    const float bb = (handTag == 'L') ? 0.96f : 0.14f;
    auto cl = [](float v) -> uint32_t { return v <= 0.0f ? 0u : v >= 255.0f ? 255u : (uint32_t)v; };
    for (int y = 0; y < ph; y++) {
        int dy = py0 + y; if (dy < 0 || dy >= H) continue;
        for (int x = 0; x < pw; x++) {
            int dx = px0 + x; if (dx < 0 || dx >= W) continue;
            if ((x == 0 || x == pw - 1) && (y == 0 || y == ph - 1)) continue;
            int gx = (x - 2 * sc) / sc;
            int gy = (y - 2 * sc) / sc;
            bool on = (x >= 2 * sc && y >= 2 * sc && gx >= 0 && gx < 5 && gy >= 0 && gy < 7 && ((g[gy] >> (4 - gx)) & 1));
            float r = on ? 0.05f : br;
            float gr = on ? 0.07f : bg;
            float b = on ? 0.10f : bb;
            float a = 0.95f;
            if (premul) {
                uint32_t R = cl(r * a * 255.0f), G = cl(gr * a * 255.0f), B = cl(b * a * 255.0f), A = cl(a * 255.0f);
                buf[(size_t)dy * W + dx] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | (A << 24);
            } else {
                uint32_t R = cl(r * 255.0f), G = cl(gr * 255.0f), B = cl(b * 255.0f), A = cl(a * 255.0f);
                buf[(size_t)dy * W + dx] = R | (G << 8) | (B << 16) | (A << 24);
            }
        }
    }
}

// Renders an authentic Kenney controller glyph into straight RGBA (for UE3 Texture2D UI_GFxGamepadButtons_p.*).
inline bool RenderKenneyVRIconRGBA(int w, int h, KenneyGlyphId glyphId, VRIconKind fallbackKind, char handTag,
                                   std::vector<uint32_t>& out)
{
    if (w < 16 || h < 16 || w > 512 || h > 512) return false;
    if (glyphId == kKgNone)
        return RenderVRIconRGBA(w, h, fallbackKind, nullptr, nullptr, out);

    uint32_t src[64 * 64];
    if (!kenney::DecodeKenneyGlyph(glyphId, src))
        return RenderVRIconRGBA(w, h, fallbackKind, nullptr, nullptr, out);

    out.assign((size_t)w * h, 0);
    auto cl = [](float v) -> uint32_t { return v <= 0.0f ? 0u : v >= 255.0f ? 255u : (uint32_t)v; };
    const float invW = 1.0f / (float)w;
    const float invH = 1.0f / (float)h;
    const float fill = 0.90f;
    const float margin = (1.0f - fill) * 0.5f;

    for (int y = 0; y < h; y++) {
        float ny = ((y + 0.5f) * invH) * 2.0f - 1.0f;
        float v = (((y + 0.5f) * invH) - margin) / fill;
        for (int x = 0; x < w; x++) {
            float nx = ((x + 0.5f) * invW) * 2.0f - 1.0f;
            float u = (((x + 0.5f) * invW) - margin) / fill;
            float rad = sqrtf(nx * nx + ny * ny);
            float bgA = Clamp01((0.96f - rad) / 0.28f) * 0.52f;
            float r = 0.03f, g = 0.05f, b = 0.09f, a = bgA;

            float sr, sg, sb, sa;
            kenney::SampleKenneyBilinear(src, u, v, sr, sg, sb, sa);
            if (sa > 0.005f) {
                float outA = sa + a * (1.0f - sa);
                if (outA > 0.001f) {
                    r = (sr * sa + r * a * (1.0f - sa)) / outA;
                    g = (sg * sa + g * a * (1.0f - sa)) / outA;
                    b = (sb * sa + b * a * (1.0f - sa)) / outA;
                }
                a = outA;
            }
            if (a > 0.005f) {
                out[(size_t)y * w + x] = cl(r * 255.0f) | (cl(g * 255.0f) << 8) | (cl(b * 255.0f) << 16) | (cl(a * 255.0f) << 24);
            }
        }
    }
    if (handTag == 'L' || handTag == 'R')
        DrawCornerHandTag(out.data(), w, h, 0, 0, w < h ? w : h, handTag, false, true);
    return true;
}

// Renders a Cybertronian hex badge with an authentic Kenney controller glyph inside (premultiplied RGBA/BGRA).
inline void RenderKenneyBadge(KenneyGlyphId glyphId, VRIconKind kind, char handTag, int S, bool rgba,
                              std::vector<uint32_t>& out)
{
    if (glyphId == kKgNone) {
        RenderBadge(kind, S, rgba, out);
        return;
    }
    uint32_t src[64 * 64];
    if (!kenney::DecodeKenneyGlyph(glyphId, src)) {
        RenderBadge(kind, S, rgba, out);
        return;
    }
    out.assign((size_t)S * S, 0);
    const RGB ac = AccentFor(kind != kVRIcoNone ? kind : kVRIcoButtonA);
    auto cl = [](float v) -> uint32_t { return v <= 0.0f ? 0u : v >= 255.0f ? 255u : (uint32_t)v; };
    for (int y = 0; y < S; ++y) {
        const float vy = ((y + 0.5f) / (float)S) * 2.0f - 1.0f;
        const float v = vy * 0.82f + 0.5f;
        for (int x = 0; x < S; ++x) {
            const float ux = ((x + 0.5f) / (float)S) * 2.0f - 1.0f;
            const float u = ux * 0.82f + 0.5f;
            float hex = SdHexFlat(ux, vy, 0.82f);
            if (hex > 0.16f) continue;
            float r = 0, g = 0, b = 0, a = 0;
            if (hex < 0.0f) {
                float glow = expf(hex * 4.5f) * 0.28f;
                r = 0.04f + ac.r * (0.10f + glow);
                g = 0.07f + ac.g * (0.10f + glow);
                b = 0.11f + ac.b * (0.10f + glow);
                a = 0.86f;
            }
            float rim = Clamp01(1.0f - fabsf(hex + 0.02f) / 0.055f);
            float bloom = hex >= 0.0f ? expf(-hex * 16.0f) * 0.52f : 0.0f;
            if (rim > 0.01f) {
                r = r * (1.0f - rim) + (ac.r * 0.65f + 0.35f) * rim;
                g = g * (1.0f - rim) + (ac.g * 0.65f + 0.35f) * rim;
                b = b * (1.0f - rim) + (ac.b * 0.65f + 0.35f) * rim;
                a = fmaxf(a, rim * 0.98f);
            } else if (bloom > 0.01f) {
                r = ac.r; g = ac.g; b = ac.b; a = bloom;
            }
            if (hex < -0.02f && u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f) {
                float sr, sg, sb, sa;
                kenney::SampleKenneyBilinear(src, u, v, sr, sg, sb, sa);
                if (sa > 0.01f) {
                    r = r * (1.0f - sa) + sr * sa;
                    g = g * (1.0f - sa) + sg * sa;
                    b = b * (1.0f - sa) + sb * sa;
                    a = fmaxf(a, sa);
                }
            }
            if (a > 0.01f) {
                uint32_t R = cl(r * a * 255.0f), G = cl(g * a * 255.0f), B = cl(b * a * 255.0f), A = cl(a * 255.0f);
                out[(size_t)y * S + x] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | (A << 24);
            }
        }
    }
    if (handTag == 'L' || handTag == 'R')
        DrawCornerHandTag(out.data(), S, S, S / 8, S / 8, (S * 3) / 4, handTag, true, rgba);
}

// Alpha-blends a Kenney glyph into an existing premultiplied RGBA/BGRA buffer (used by BuildControlHintBanner).
inline void BlitKenneyGlyphToPremul(uint32_t* dst, int dstW, int dstH, int dx, int dy, int size,
                                    KenneyGlyphId glyphId, char handTag, bool rgba)
{
    if (!dst || glyphId == kKgNone || size <= 4) return;
    uint32_t src[64 * 64];
    if (!kenney::DecodeKenneyGlyph(glyphId, src)) return;
    auto cl = [](float v) -> uint32_t { return v <= 0.0f ? 0u : v >= 255.0f ? 255u : (uint32_t)v; };
    for (int y = 0; y < size; y++) {
        int py = dy + y; if (py < 0 || py >= dstH) continue;
        float v = (y + 0.5f) / (float)size;
        for (int x = 0; x < size; x++) {
            int px = dx + x; if (px < 0 || px >= dstW) continue;
            float u = (x + 0.5f) / (float)size;
            float sr, sg, sb, sa;
            kenney::SampleKenneyBilinear(src, u, v, sr, sg, sb, sa);
            if (sa <= 0.01f) continue;
            uint32_t d = dst[(size_t)py * dstW + px];
            float da = (float)((d >> 24) & 0xFF) * (1.0f / 255.0f);
            float dr = (float)((rgba ? d : (d >> 16)) & 0xFF) * (1.0f / 255.0f);
            float dg = (float)((d >> 8) & 0xFF) * (1.0f / 255.0f);
            float db = (float)((rgba ? (d >> 16) : d) & 0xFF) * (1.0f / 255.0f);
            float outR = sr * sa + dr * (1.0f - sa);
            float outG = sg * sa + dg * (1.0f - sa);
            float outB = sb * sa + db * (1.0f - sa);
            float outA = sa + da * (1.0f - sa);
            uint32_t R = cl(outR * 255.0f), G = cl(outG * 255.0f), B = cl(outB * 255.0f), A = cl(outA * 255.0f);
            dst[(size_t)py * dstW + px] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | (A << 24);
        }
    }
    if (handTag == 'L' || handTag == 'R')
        DrawCornerHandTag(dst, dstW, dstH, dx, dy, size, handTag, true, rgba);
}

}  // namespace vricon
