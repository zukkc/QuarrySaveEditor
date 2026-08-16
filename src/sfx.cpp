#include "sfx.h"
#include <mmsystem.h>
#include "resource.h"
#include "comp/deflate.h"
#include <cmath>
#include <cstdlib>
#include <vector>
#include <algorithm>
#include <cstdint>

namespace sfx {

namespace {

const int   kRate = 22050;
const float kPI   = 3.14159265358979323846f;

HWAVEOUT g_dev = nullptr;
bool     g_muted = false;
bool     g_ready = false;

struct Buf { std::vector<short> pcm; };
Buf g_cue[(int)Cue::Count];

// A small pool so overlapping cues do not cut each other off.
const int kVoices = 10;
WAVEHDR g_hdr[kVoices];
bool    g_prepared[kVoices] = { false };

// --- synthesis helpers ------------------------------------------------------
inline float Clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

// xorshift: deterministic, so a build always sounds identical
inline float Noise()
{
    static uint32_t s = 0x9E3779B9u;
    s ^= s << 13; s ^= s >> 17; s ^= s << 5;
    return (float)((int32_t)s) / 2147483648.0f;
}

struct Gen {
    std::vector<float> f;
    int rate = kRate;
    explicit Gen(float seconds) : f((size_t)(kRate * seconds), 0.0f) {}
    size_t n() const { return f.size(); }
    float t(size_t i) const { return (float)i / (float)rate; }
};

// exponential decay, optionally with a short attack to avoid a click
inline float Env(float t, float attack, float decay)
{
    if (t < attack) return attack > 0 ? t / attack : 1.0f;
    return expf(-(t - attack) / decay);
}

// A plucked tone: sine plus a quieter octave, decaying.
void AddTone(Gen& g, float freq, float amp, float attack, float decay,
             float bendTo = 0.0f)
{
    float phase = 0.0f;
    for (size_t i = 0; i < g.n(); ++i) {
        float t = g.t(i);
        float k = (bendTo > 0.0f) ? (freq + (bendTo - freq) * (t / (g.n() / (float)g.rate)))
                                  : freq;
        phase += k / g.rate;
        float e = Env(t, attack, decay);
        g.f[i] += e * amp * (sinf(phase * 2 * kPI) * 0.8f +
                             sinf(phase * 4 * kPI) * 0.2f);
    }
}

// Low-passed noise burst, for ticks and thuds.
void AddNoise(Gen& g, float amp, float attack, float decay, float lowPass)
{
    float prev = 0.0f;
    for (size_t i = 0; i < g.n(); ++i) {
        float t = g.t(i);
        float nz = Noise();
        prev = prev + lowPass * (nz - prev);
        g.f[i] += Env(t, attack, decay) * amp * prev;
    }
}

Buf Finish(Gen& g, float gain)
{
    Buf b;
    b.pcm.resize(g.n());
    // short fade at both ends: a hard edge is audible as a click
    size_t fade = (size_t)(kRate * 0.004f);
    for (size_t i = 0; i < g.n(); ++i) {
        float v = g.f[i] * gain;
        if (i < fade)              v *= (float)i / fade;
        if (i + fade > g.n())      v *= (float)(g.n() - i) / fade;
        b.pcm[i] = (short)Clampf(v * 32767.0f, -32768.0f, 32767.0f);
    }
    return b;
}

// --- the palette ------------------------------------------------------------
// Deliberately quiet and short. Interface sound that draws attention to itself
// becomes intolerable by the twentieth click.
void Render()
{
    {   // Click: soft wooden tap
        Gen g(0.070f);
        AddNoise(g, 0.6f, 0.0008f, 0.018f, 0.40f);
        AddTone(g, 900.0f, 0.35f, 0.0008f, 0.030f, 620.0f);
        g_cue[(int)Cue::Click] = Finish(g, 0.147f);
    }
    {   // Toggle on: rising blip
        Gen g(0.090f);
        AddTone(g, 620.0f, 0.45f, 0.001f, 0.045f, 980.0f);
        AddNoise(g, 0.25f, 0.0008f, 0.012f, 0.5f);
        g_cue[(int)Cue::Toggle] = Finish(g, 0.133f);
    }
    {   // Toggle off: the same, falling
        Gen g(0.090f);
        AddTone(g, 900.0f, 0.40f, 0.001f, 0.045f, 560.0f);
        AddNoise(g, 0.20f, 0.0008f, 0.012f, 0.5f);
        g_cue[(int)Cue::ToggleOff] = Finish(g, 0.133f);
    }
    {   // Step: dry pip for +/- nudges
        Gen g(0.045f);
        AddTone(g, 1450.0f, 0.30f, 0.0006f, 0.016f);
        g_cue[(int)Cue::Step] = Finish(g, 0.107f);
    }
    {   // Open: short upward sweep
        Gen g(0.150f);
        AddTone(g, 380.0f, 0.35f, 0.004f, 0.070f, 720.0f);
        AddNoise(g, 0.18f, 0.004f, 0.040f, 0.25f);
        g_cue[(int)Cue::Open] = Finish(g, 0.120f);
    }
    {   // Close: downward
        Gen g(0.130f);
        AddTone(g, 700.0f, 0.32f, 0.003f, 0.060f, 340.0f);
        g_cue[(int)Cue::Close] = Finish(g, 0.107f);
    }
    {   // Confirm: two-note interval, a fifth apart
        Gen g(0.330f);
        AddTone(g, 587.33f, 0.34f, 0.004f, 0.130f);      // D5
        Gen g2(0.330f);
        AddTone(g2, 880.00f, 0.30f, 0.004f, 0.150f);     // A5
        size_t off = (size_t)(kRate * 0.085f);
        for (size_t i = 0; i + off < g.n(); ++i) g.f[i + off] += g2.f[i];
        g_cue[(int)Cue::Confirm] = Finish(g, 0.133f);
    }
    {   // Load: three rising notes, the most "something happened" cue
        Gen g(0.520f);
        const float notes[3] = { 523.25f, 659.25f, 783.99f };   // C5 E5 G5
        for (int k = 0; k < 3; ++k) {
            Gen t(0.330f);
            AddTone(t, notes[k], 0.30f, 0.004f, 0.140f);
            size_t off = (size_t)(kRate * 0.075f * k);
            for (size_t i = 0; i + off < g.n() && i < t.n(); ++i) g.f[i + off] += t.f[i];
        }
        g_cue[(int)Cue::Load] = Finish(g, 0.133f);
    }
    {   // Delete: low thud, no pitch to speak of
        Gen g(0.220f);
        AddTone(g, 150.0f, 0.55f, 0.002f, 0.070f, 90.0f);
        AddNoise(g, 0.45f, 0.001f, 0.050f, 0.12f);
        g_cue[(int)Cue::Delete] = Finish(g, 0.160f);
    }
    {   // Error: flat minor second, deliberately sour
        Gen g(0.240f);
        AddTone(g, 300.0f, 0.34f, 0.003f, 0.090f);
        AddTone(g, 318.0f, 0.34f, 0.003f, 0.090f);
        g_cue[(int)Cue::Error] = Finish(g, 0.133f);
    }
}

} // namespace

// ---------------------------------------------------------------------------
bool Init()
{
    if (g_ready) return true;
    Render();

    WAVEFORMATEX wf;
    ZeroMemory(&wf, sizeof(wf));
    wf.wFormatTag      = WAVE_FORMAT_PCM;
    wf.nChannels       = 1;
    wf.nSamplesPerSec  = kRate;
    wf.wBitsPerSample  = 16;
    wf.nBlockAlign     = (WORD)(wf.nChannels * wf.wBitsPerSample / 8);
    wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;

    if (waveOutOpen(&g_dev, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
        g_dev = nullptr;                 // no device: stay silent, never fail
        return false;
    }
    ZeroMemory(g_hdr, sizeof(g_hdr));
    g_ready = true;
    return true;
}

void Shutdown()
{
    if (!g_dev) { g_ready = false; return; }
    waveOutReset(g_dev);
    for (int i = 0; i < kVoices; ++i)
        if (g_prepared[i]) {
            waveOutUnprepareHeader(g_dev, &g_hdr[i], sizeof(WAVEHDR));
            g_prepared[i] = false;
        }
    waveOutClose(g_dev);
    g_dev = nullptr;
    g_ready = false;
}

bool Muted()          { return g_muted; }
void SetMuted(bool m) { g_muted = m; if (m && g_dev) waveOutReset(g_dev); }

void Play(Cue c)
{
    if (!g_ready || g_muted || !g_dev) return;
    int idx = (int)c;
    if (idx < 0 || idx >= (int)Cue::Count) return;
    Buf& b = g_cue[idx];
    if (b.pcm.empty()) return;

    for (int i = 0; i < kVoices; ++i) {
        WAVEHDR& h = g_hdr[i];
        if (g_prepared[i]) {
            if (!(h.dwFlags & WHDR_DONE)) continue;      // still sounding
            waveOutUnprepareHeader(g_dev, &h, sizeof(WAVEHDR));
            g_prepared[i] = false;
        }
        ZeroMemory(&h, sizeof(h));
        h.lpData         = (LPSTR)b.pcm.data();          // cue buffers outlive playback
        h.dwBufferLength = (DWORD)(b.pcm.size() * sizeof(short));
        if (waveOutPrepareHeader(g_dev, &h, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) return;
        g_prepared[i] = true;
        waveOutWrite(g_dev, &h, sizeof(WAVEHDR));
        return;
    }
    // every voice busy: drop the cue rather than stall the UI thread
}

// ===========================================================================
//  Background music
// ===========================================================================
namespace {
HWAVEOUT g_mdev = nullptr;
std::vector<short> g_music;
WAVEHDR g_mhdr;
bool g_mprepared = false;
bool g_mmuted = false;
bool g_mpaused = false;
int  g_mrate = kRate;

// Start or stop the looping buffer without touching the user's mute choice.
void MusicApply()
{
    if (!g_mdev || !g_mprepared) return;
    bool shouldPlay = !g_mmuted && !g_mpaused;
    if (shouldPlay) {
        if (g_mhdr.dwFlags & WHDR_INQUEUE) return;      // already going
        g_mhdr.dwFlags = WHDR_PREPARED | WHDR_BEGINLOOP | WHDR_ENDLOOP;
        g_mhdr.dwLoops = 0x7FFFFFFF;
        waveOutWrite(g_mdev, &g_mhdr, sizeof(WAVEHDR));
    } else {
        waveOutReset(g_mdev);                            // stops, returns buffer
    }
}
}

bool MusicInit()
{
    if (g_mdev) return true;

    HMODULE mod = GetModuleHandleW(nullptr);
    HRSRC r = FindResourceW(mod, MAKEINTRESOURCEW(IDR_MUSIC), RT_RCDATA);
    if (!r) return false;
    HGLOBAL g = LoadResource(mod, r);
    if (!g) return false;
    const uint8_t* p = (const uint8_t*)LockResource(g);
    DWORD n = SizeofResource(mod, r);
    if (!p || n < 12 || memcmp(p, "QMUS", 4) != 0) return false;

    uint32_t samples, rate;
    memcpy(&samples, p + 4, 4);
    memcpy(&rate,    p + 8, 4);
    if (samples == 0 || samples > 40u * 1024 * 1024) return false;

    std::vector<uint8_t> raw;
    if (!util::comp::inflateZlib(p + 12, n - 12, raw, (size_t)samples * 2)) return false;
    if (raw.size() != (size_t)samples * 2) return false;

    g_music.resize(samples);
    memcpy(g_music.data(), raw.data(), raw.size());
    g_mrate = (int)rate;

    WAVEFORMATEX wf;
    ZeroMemory(&wf, sizeof(wf));
    wf.wFormatTag      = WAVE_FORMAT_PCM;
    wf.nChannels       = 1;
    wf.nSamplesPerSec  = g_mrate;
    wf.wBitsPerSample  = 16;
    wf.nBlockAlign     = 2;
    wf.nAvgBytesPerSec = g_mrate * 2;
    if (waveOutOpen(&g_mdev, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
        g_mdev = nullptr;
        return false;
    }

    ZeroMemory(&g_mhdr, sizeof(g_mhdr));
    g_mhdr.lpData         = (LPSTR)g_music.data();
    g_mhdr.dwBufferLength = (DWORD)(g_music.size() * sizeof(short));
    g_mhdr.dwFlags        = WHDR_BEGINLOOP | WHDR_ENDLOOP;
    g_mhdr.dwLoops        = 0x7FFFFFFF;       // effectively forever
    if (waveOutPrepareHeader(g_mdev, &g_mhdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
        waveOutClose(g_mdev); g_mdev = nullptr; return false;
    }
    g_mprepared = true;
    MusicApply();
    return true;
}

void MusicShutdown()
{
    if (!g_mdev) return;
    waveOutReset(g_mdev);
    if (g_mprepared) {
        waveOutUnprepareHeader(g_mdev, &g_mhdr, sizeof(WAVEHDR));
        g_mprepared = false;
    }
    waveOutClose(g_mdev);
    g_mdev = nullptr;
}

bool MusicMuted() { return g_mmuted; }

void MusicSetMuted(bool m)
{
    if (m == g_mmuted) return;
    g_mmuted = m;
    MusicApply();
}

void MusicSetPaused(bool p)
{
    if (p == g_mpaused) return;
    g_mpaused = p;
    MusicApply();
}

bool MusicPaused() { return g_mpaused; }

} // namespace sfx
