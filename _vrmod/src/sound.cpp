// Synthesized in-memory UI & interaction sounds for TWFC-VR (menus, weapon wheel, wrist watch,
// grenades, physical props, Bink skip). Synthesized once into in-memory WAVs and played via
// winmm PlaySoundW on a dedicated worker thread so audio-device init never stalls the game/VR thread.
// Configured via [Input] UISound (0/1) and UISoundVolume (0..1).
#include "common.h"
#include <mmsystem.h>
#include <math.h>
#include <string.h>
#include <vector>
#pragma comment(lib, "winmm.lib")

namespace {

const int kRate = 22050;

struct Wav { std::vector<uint8_t> bytes; };
Wav g_wav[kSndCount];
float g_builtVolume = -1.0f;
volatile LONG g_want = -1;
HANDLE g_event = nullptr, g_thread = nullptr;
volatile long g_playedCount = 0;

void Tone(std::vector<float>& s, float at, float dur, float f0, float f1, float amp, float attack, float decay, float harm = 0.0f)
{
    int a = (int)(at * kRate), n = (int)(dur * kRate);
    if ((int)s.size() < a + n) s.resize(a + n, 0.0f);
    double ph = 0.0;
    for (int i = 0; i < n; i++) {
        float t = (float)i / kRate, k = (float)i / std::max(n, 1);
        float f = f0 + (f1 - f0) * k;
        ph += 2.0 * 3.14159265358979 * f / kRate;
        float env = std::min(attack > 0 ? t / attack : 1.0f, 1.0f) * std::min(decay > 0 ? (dur - t) / decay : 1.0f, 1.0f);
        if (env < 0) env = 0;
        s[a + i] += amp * env * (float)(sin(ph) + harm * sin(2.0 * ph));
    }
}

void Pack(Wav& w, const std::vector<float>& s, float volume)
{
    uint32_t n = (uint32_t)s.size(), data = n * 2;
    w.bytes.assign(44 + data, 0);
    uint8_t* b = w.bytes.data();
    auto u32 = [&](int o, uint32_t v) { memcpy(b + o, &v, 4); };
    auto u16 = [&](int o, uint16_t v) { memcpy(b + o, &v, 2); };
    memcpy(b, "RIFF", 4); u32(4, 36 + data); memcpy(b + 8, "WAVEfmt ", 8);
    u32(16, 16); u16(20, 1); u16(22, 1); u32(24, kRate); u32(28, kRate * 2); u16(32, 2); u16(34, 16);
    memcpy(b + 36, "data", 4); u32(40, data);
    for (uint32_t i = 0; i < n; i++) {
        float v = std::max(-1.0f, std::min(1.0f, s[i] * volume));
        int16_t q = (int16_t)(v * 32000.0f);
        memcpy(b + 44 + i * 2, &q, 2);
    }
}

void Build(float volume)
{
    std::vector<float> s;
    // kSndReveal: soft holographic shimmer up (wheel open, watch reveal)
    s.clear(); Tone(s, 0, 0.12f, 700, 1300, 0.12f, 0.03f, 0.08f, 0.2f); Pack(g_wav[kSndReveal], s, volume);
    // kSndTake: crisp tactile thump (no harsh high hiss)
    s.clear(); Tone(s, 0, 0.065f, 210, 115, 0.30f, 0.002f, 0.055f); Tone(s, 0, 0.018f, 1150, 820, 0.05f, 0.002f, 0.014f);
    Pack(g_wav[kSndTake], s, volume);
    // kSndArm: two rising beeps (grenade armed)
    s.clear(); Tone(s, 0, 0.012f, 3000, 2500, 0.15f, 0.001f, 0.01f); Tone(s, 0.02f, 0.07f, 880, 880, 0.22f, 0.004f, 0.02f, 0.3f);
    Tone(s, 0.11f, 0.11f, 1320, 1320, 0.24f, 0.004f, 0.05f, 0.3f); Pack(g_wav[kSndArm], s, volume);
    // kSndDisarm: two falling beeps (grenade disarmed)
    s.clear(); Tone(s, 0, 0.07f, 1320, 1320, 0.20f, 0.004f, 0.02f, 0.3f); Tone(s, 0.09f, 0.12f, 660, 620, 0.20f, 0.004f, 0.06f, 0.3f);
    Pack(g_wav[kSndDisarm], s, volume);
    // kSndBeep: short high pulse
    s.clear(); Tone(s, 0, 0.045f, 1760, 1760, 0.13f, 0.003f, 0.02f, 0.2f); Pack(g_wav[kSndBeep], s, volume);
    // kSndThrow: clean tonal swoop (no white-noise hiss)
    s.clear(); Tone(s, 0, 0.14f, 220, 540, 0.14f, 0.02f, 0.10f, 0.15f);
    Pack(g_wav[kSndThrow], s, volume);
    // kSndPop: clean warm pop (no white-noise hiss)
    s.clear(); Tone(s, 0, 0.10f, 440, 120, 0.18f, 0.003f, 0.08f, 0.10f);
    Pack(g_wav[kSndPop], s, volume);
    // kSndBack: low descending click (menu close, cancel, Bink skip)
    s.clear(); Tone(s, 0, 0.09f, 420, 260, 0.24f, 0.003f, 0.07f); Tone(s, 0, 0.015f, 1600, 1400, 0.08f, 0.001f, 0.01f);
    Pack(g_wav[kSndBack], s, volume);
    // kSndMeleeReady: crisp subtle Energon metallic chime
    s.clear(); Tone(s, 0, 0.022f, 2200, 2750, 0.09f, 0.002f, 0.018f, 0.15f);
    Tone(s, 0.018f, 0.055f, 1380, 1840, 0.10f, 0.004f, 0.042f, 0.25f);
    Pack(g_wav[kSndMeleeReady], s, volume);
    // kSndHover: ultra-soft UI tick
    s.clear(); Tone(s, 0, 0.018f, 1500, 1950, 0.06f, 0.002f, 0.014f, 0.1f);
    Pack(g_wav[kSndHover], s, volume);
    g_builtVolume = volume;
}

DWORD WINAPI Player(void*)
{
    for (;;) {
        WaitForSingleObject(g_event, INFINITE);
        LONG k = InterlockedExchange(&g_want, -1);
        if (k < 0 || k >= kSndCount) continue;
        float vol = std::max(0.0f, std::min(g_cfg.uiSoundVolume, 1.0f));
        if (vol != g_builtVolume) Build(vol);
        if (!g_wav[k].bytes.empty()) {
            PlaySoundW((LPCWSTR)g_wav[k].bytes.data(), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
            InterlockedIncrement(&g_playedCount);
        }
    }
}

}  // namespace

void VRSound(int kind)
{
    if (!g_cfg.uiSound || kind < 0 || kind >= kSndCount) return;
    if (!g_thread) {
        g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_thread = CreateThread(nullptr, 0, Player, nullptr, 0, nullptr);
        if (!g_thread) return;
    }
    InterlockedExchange(&g_want, kind);
    SetEvent(g_event);
}

long VRSoundPlayedCount()
{
    return g_playedCount;
}
