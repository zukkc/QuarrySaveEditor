// ============================================================================
//  sfx.h - procedurally synthesised interface sounds.
//
//  Nothing is shipped as audio data: every cue is generated into 16-bit mono
//  PCM at startup from oscillators, envelopes and filtered noise, then handed
//  to waveOut. That keeps the binary free of audio assets and means the whole
//  palette can be retuned by changing numbers.
//
//  The generator idiom (envelope * (oscillator stack + low-passed noise), then
//  clamp into int16) follows the wave synthesis in TheLastOfMe's audio.cpp.
// ============================================================================
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace sfx {

enum class Cue {
    // No hover cue: pointer travel across a list fires row changes continuously
    // and any sound on that becomes a stutter.
    Click,      // generic press
    Toggle,     // flag switched on
    ToggleOff,  // flag switched off
    Step,       // stepper nudge
    Open,       // menu or panel opening
    Close,      // dismissed
    Confirm,    // an edit was written
    Load,       // a save went into the game
    Delete,     // destructive
    Error,      // refused
    Count
};

// Opens the output device and renders every cue. Safe to call twice; failure is
// silent, since audio is a nicety and must never block the app.
bool Init();
void Shutdown();

void Play(Cue c);

bool Muted();
void SetMuted(bool m);

// --- background music -------------------------------------------------------
// A single pre-looped PCM buffer handed to waveOut with WHDR_BEGINLOOP /
// WHDR_ENDLOOP, so the driver repeats it without any streaming code. The loop
// seam is crossfaded when the asset is built, not at runtime.
bool MusicInit();
void MusicShutdown();
bool MusicMuted();
void MusicSetMuted(bool m);

// Pausing is separate from muting: the app pauses music while it is in the
// background, and that must not overwrite what the user chose. Resuming only
// starts playback again if the user has not muted it.
void MusicSetPaused(bool p);
bool MusicPaused();

} // namespace sfx
