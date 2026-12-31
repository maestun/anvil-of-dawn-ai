#pragma once
#include <cstddef>
#include <cstdint>

// Platform-agnostic system abstraction layer for Anvil of Dawn.
// Game code includes ONLY "sys/sys.h" and never any platform SDK (SDL, Win32, Cocoa, etc.).

enum class SysKey : uint16_t {
    Unknown = 0,
    Up, Down, Left, Right,
    W, A, S, D, Q, E, F, B, I, J, L, M, N, O, P, U,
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

// Platform-agnostic File & Storage I/O abstraction.
// Future backends may map these to ROM/cartridge buffers, console save slots, or virtual storage.
struct SysFile;

enum class SysSeekOrigin : uint8_t {
    Set = 0,
    Cur = 1,
    End = 2
};

enum class SysFileMode : uint8_t {
    Read = 0,
    Write = 1
};

using SysDirCallback = void (*)(void* userdata, const char* fullPath, const char* fileName, uint64_t sizeBytes);

SysFile* sysFileOpen(const char* path, SysFileMode mode);
void     sysFileClose(SysFile* file);
size_t   sysFileRead(SysFile* file, void* dst, size_t bytes);
size_t   sysFileWrite(SysFile* file, const void* src, size_t bytes);
bool     sysFileSeek(SysFile* file, int64_t offset, SysSeekOrigin origin);
int64_t  sysFileTell(SysFile* file);
bool     sysFileSize(const char* path, uint64_t& outSize);
bool     sysDirEnsure(const char* dirPath);
bool     sysDirEnumerateFiles(const char* dirPath, SysDirCallback callback, void* userdata);
