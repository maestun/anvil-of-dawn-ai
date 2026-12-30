#pragma once
#include <cstdint>

// Platform-agnostic system abstraction layer for Anvil of Dawn.
// Game code includes ONLY "sys/sys.h" and never any platform SDK (SDL, Win32, Cocoa, etc.).

enum class SysKey : uint16_t {
    Unknown = 0,
    Up, Down, Left, Right,
    W, A, S, D, Q, E, F, B, I, J, L, M, N, O, U,
    Space, Return, Escape, Tab, Backspace,
    Num1, Num2, Num3, Num4, Num5, Num6, Num7, Num8, Num9,
    LeftBracket, RightBracket,
    F5, F9, F11
};

enum class SysEventType : uint8_t {
    None = 0,
    Quit,
    KeyDown,
    MouseMove,
    MouseDown,
    MouseUp,
    TextInput
};

enum class SysMouseButton : uint8_t {
    None = 0,
    Left = 1,
    Middle = 2,
    Right = 3
};

struct SysEvent {
    SysEventType type = SysEventType::None;
    SysKey key = SysKey::Unknown;
    bool modAlt = false;
    bool modCtrl = false;
    SysMouseButton mouseButton = SysMouseButton::None;
    int mouseX = 0; // Virtual framebuffer X (0..virtualW-1)
    int mouseY = 0; // Virtual framebuffer Y (0..virtualH-1)
    char textChar = 0; // Printable ASCII character for TextInput
};

using SysAudioCallback = void (*)(void* userdata, int16_t* stereoS16Out, int frameCount);

// Video & Window lifecycle
bool sysVideoInit(const char* title, int virtualW, int virtualH, int logicalAspectH, int scale);
void sysVideoShutdown();
void sysVideoPresentARGB(const uint32_t* argb8888Pixels, int width, int height);
void sysVideoToggleFullscreen();
void sysSetCursorVisible(bool visible);
const char* sysGetLastError();

// Events & Timing
bool sysPollEvent(SysEvent& outEvent);
uint32_t sysGetTicksMs();
void sysDelayMs(uint32_t ms);

// Audio output (stereo 16-bit signed PCM pull callback)
bool sysAudioInit(int sampleRate, int bufferFrames, SysAudioCallback callback, void* userdata);
void sysAudioShutdown();

// Optional native General MIDI synthesizer (e.g. macOS CoreAudio DLS Synth).
// Returns false if unavailable, in which case Audio falls back to its built-in software synth.
bool sysMidiInit();
void sysMidiShutdown();
void sysMidiSend(uint8_t status, uint8_t d1, uint8_t d2);
void sysMidiAllNotesOff();
