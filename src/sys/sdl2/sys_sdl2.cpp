#include "sys/sys.h"
#include <SDL.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

#ifdef __APPLE__
#include <AudioToolbox/AudioToolbox.h>
#endif

namespace {

SDL_Window* gWindow = nullptr;
SDL_Renderer* gRenderer = nullptr;
SDL_Texture* gTexture = nullptr;
bool gFullscreen = false;
int gVirtW = 320;
int gVirtH = 200;
int gLogicalH = 240;

SDL_AudioDeviceID gAudioDev = 0;
SysAudioCallback gAudioCb = nullptr;
void* gAudioUserdata = nullptr;

void sdlAudioTrampoline(void* /*userdata*/, Uint8* stream, int len) {
    if (!gAudioCb) {
        std::memset(stream, 0, static_cast<size_t>(len));
        return;
    }
    int frames = len / (2 * static_cast<int>(sizeof(int16_t)));
    gAudioCb(gAudioUserdata, reinterpret_cast<int16_t*>(stream), frames);
}

SysKey mapSdlKey(SDL_Keycode k) {
    switch (k) {
        case SDLK_UP:           return SysKey::Up;
        case SDLK_DOWN:         return SysKey::Down;
        case SDLK_LEFT:         return SysKey::Left;
        case SDLK_RIGHT:        return SysKey::Right;
        case SDLK_w:            return SysKey::W;
        case SDLK_a:            return SysKey::A;
        case SDLK_s:            return SysKey::S;
        case SDLK_d:            return SysKey::D;
        case SDLK_q:            return SysKey::Q;
        case SDLK_e:            return SysKey::E;
        case SDLK_f:            return SysKey::F;
        case SDLK_i:            return SysKey::I;
        case SDLK_b:            return SysKey::B;
        case SDLK_j:            return SysKey::J;
        case SDLK_l:            return SysKey::L;
        case SDLK_m:            return SysKey::M;
        case SDLK_n:            return SysKey::N;
        case SDLK_o:            return SysKey::O;
        case SDLK_p:            return SysKey::P;
        case SDLK_u:            return SysKey::U;
        case SDLK_SPACE:        return SysKey::Space;
        case SDLK_RETURN:       return SysKey::Return;
        case SDLK_ESCAPE:       return SysKey::Escape;
        case SDLK_TAB:          return SysKey::Tab;
        case SDLK_1:            return SysKey::Num1;
        case SDLK_2:            return SysKey::Num2;
        case SDLK_3:            return SysKey::Num3;
        case SDLK_4:            return SysKey::Num4;
        case SDLK_5:            return SysKey::Num5;
        case SDLK_6:            return SysKey::Num6;
        case SDLK_7:            return SysKey::Num7;
        case SDLK_8:            return SysKey::Num8;
        case SDLK_9:            return SysKey::Num9;
        case SDLK_LEFTBRACKET:  return SysKey::LeftBracket;
        case SDLK_RIGHTBRACKET: return SysKey::RightBracket;
        case SDLK_F5:           return SysKey::F5;
        case SDLK_F9:           return SysKey::F9;
        case SDLK_F11:          return SysKey::F11;
        case SDLK_BACKSPACE:    return SysKey::Backspace;
        default:                return SysKey::Unknown;
    }
}

void mapLogicalToVirtual(int lx, int ly, int& vx, int& vy) {
    vx = std::clamp(lx, 0, gVirtW - 1);
    vy = std::clamp((ly * gVirtH) / gLogicalH, 0, gVirtH - 1);
}

} // namespace

bool sysVideoInit(const char* title, int virtualW, int virtualH, int logicalAspectH, int scale) {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_TIMER) != 0) {
        return false;
    }

    gVirtW = virtualW;
    gVirtH = virtualH;
    gLogicalH = logicalAspectH;

    gWindow = SDL_CreateWindow(
        title,
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        virtualW * scale, logicalAspectH * scale,
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI
    );
    if (!gWindow) return false;

    gRenderer = SDL_CreateRenderer(gWindow, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!gRenderer) {
        gRenderer = SDL_CreateRenderer(gWindow, -1, SDL_RENDERER_SOFTWARE);
    }
    if (!gRenderer) return false;

    SDL_RenderSetLogicalSize(gRenderer, virtualW, logicalAspectH);
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");

    gTexture = SDL_CreateTexture(gRenderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, virtualW, virtualH);
    return gTexture != nullptr;
}

void sysVideoShutdown() {
    if (gTexture)  { SDL_DestroyTexture(gTexture); gTexture = nullptr; }
    if (gRenderer) { SDL_DestroyRenderer(gRenderer); gRenderer = nullptr; }
    if (gWindow)   { SDL_DestroyWindow(gWindow); gWindow = nullptr; }
}

void sysVideoPresentARGB(const uint32_t* argb8888Pixels, int width, int height) {
    if (!gRenderer || !gTexture || !argb8888Pixels) return;
    SDL_UpdateTexture(gTexture, nullptr, argb8888Pixels, width * static_cast<int>(sizeof(uint32_t)));
    SDL_SetRenderDrawColor(gRenderer, 0, 0, 0, 255);
    SDL_RenderClear(gRenderer);
    SDL_Rect dst{0, 0, gVirtW, gLogicalH};
    SDL_RenderCopy(gRenderer, gTexture, nullptr, &dst);
    SDL_RenderPresent(gRenderer);
}

void sysVideoToggleFullscreen() {
    if (!gWindow) return;
    gFullscreen = !gFullscreen;
    SDL_SetWindowFullscreen(gWindow, gFullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
}

void sysSetCursorVisible(bool visible) {
    SDL_ShowCursor(visible ? SDL_ENABLE : SDL_DISABLE);
}

const char* sysGetLastError() {
    return SDL_GetError();
}

bool sysPollEvent(SysEvent& outEvent) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        outEvent = SysEvent{};
        if (ev.type == SDL_QUIT) {
            outEvent.type = SysEventType::Quit;
            return true;
        }
        if (ev.type == SDL_TEXTINPUT) {
            char ch = ev.text.text[0];
            if (ch >= 32 && ch <= 126) {
                outEvent.type = SysEventType::TextInput;
                outEvent.textChar = ch;
                return true;
            }
        }
        if (ev.type == SDL_KEYDOWN) {
            outEvent.type = SysEventType::KeyDown;
            outEvent.key = mapSdlKey(ev.key.keysym.sym);
            outEvent.modAlt = (ev.key.keysym.mod & KMOD_ALT) != 0;
            outEvent.modCtrl = (ev.key.keysym.mod & KMOD_CTRL) != 0;
            return true;
        }
        if (ev.type == SDL_MOUSEMOTION) {
            outEvent.type = SysEventType::MouseMove;
            mapLogicalToVirtual(ev.motion.x, ev.motion.y, outEvent.mouseX, outEvent.mouseY);
            return true;
        }
        if (ev.type == SDL_MOUSEBUTTONDOWN || ev.type == SDL_MOUSEBUTTONUP) {
            outEvent.type = (ev.type == SDL_MOUSEBUTTONDOWN) ? SysEventType::MouseDown : SysEventType::MouseUp;
            mapLogicalToVirtual(ev.button.x, ev.button.y, outEvent.mouseX, outEvent.mouseY);
            if (ev.button.button == SDL_BUTTON_LEFT) outEvent.mouseButton = SysMouseButton::Left;
            else if (ev.button.button == SDL_BUTTON_RIGHT) outEvent.mouseButton = SysMouseButton::Right;
            else if (ev.button.button == SDL_BUTTON_MIDDLE) outEvent.mouseButton = SysMouseButton::Middle;
            return true;
        }
    }
    return false;
}

uint32_t sysGetTicksMs() {
    return SDL_GetTicks();
}

void sysDelayMs(uint32_t ms) {
    SDL_Delay(ms);
}

bool sysAudioInit(int sampleRate, int bufferFrames, SysAudioCallback callback, void* userdata) {
    gAudioCb = callback;
    gAudioUserdata = userdata;

    SDL_AudioSpec want{}, have{};
    want.freq = sampleRate;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = static_cast<Uint16>(bufferFrames);
    want.callback = &sdlAudioTrampoline;
    want.userdata = nullptr;

    gAudioDev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (gAudioDev == 0) return false;
    SDL_PauseAudioDevice(gAudioDev, 0);
    return true;
}

void sysAudioShutdown() {
    if (gAudioDev != 0) {
        SDL_CloseAudioDevice(gAudioDev);
        gAudioDev = 0;
    }
    gAudioCb = nullptr;
    gAudioUserdata = nullptr;
}

#ifdef __APPLE__
namespace {
AUGraph gMidiGraph = nullptr;
AudioUnit gMidiSynth = nullptr;
} // namespace

bool sysMidiInit() {
    // Skip hardware audio unit when running headlessly (SDL_AUDIODRIVER=dummy)
    const char* drv = std::getenv("SDL_AUDIODRIVER");
    if (drv && std::strcmp(drv, "dummy") == 0) return false;
    if (gMidiGraph) return true;

    if (NewAUGraph(&gMidiGraph) != noErr) return false;

    AudioComponentDescription synthDesc{};
    synthDesc.componentType = kAudioUnitType_MusicDevice;
    synthDesc.componentSubType = kAudioUnitSubType_DLSSynth;
    synthDesc.componentManufacturer = kAudioUnitManufacturer_Apple;

    AudioComponentDescription outDesc{};
    outDesc.componentType = kAudioUnitType_Output;
    outDesc.componentSubType = kAudioUnitSubType_DefaultOutput;
    outDesc.componentManufacturer = kAudioUnitManufacturer_Apple;

    AUNode synthNode = 0, outNode = 0;
    if (AUGraphAddNode(gMidiGraph, &synthDesc, &synthNode) != noErr ||
        AUGraphAddNode(gMidiGraph, &outDesc, &outNode) != noErr ||
        AUGraphConnectNodeInput(gMidiGraph, synthNode, 0, outNode, 0) != noErr ||
        AUGraphOpen(gMidiGraph) != noErr ||
        AUGraphNodeInfo(gMidiGraph, synthNode, nullptr, &gMidiSynth) != noErr ||
        AUGraphInitialize(gMidiGraph) != noErr ||
        AUGraphStart(gMidiGraph) != noErr) {
        sysMidiShutdown();
        return false;
    }
    return true;
}

void sysMidiShutdown() {
    if (gMidiGraph) {
        AUGraphStop(gMidiGraph);
        AUGraphUninitialize(gMidiGraph);
        AUGraphClose(gMidiGraph);
        DisposeAUGraph(gMidiGraph);
        gMidiGraph = nullptr;
        gMidiSynth = nullptr;
    }
}

void sysMidiSend(uint8_t status, uint8_t d1, uint8_t d2) {
    if (gMidiSynth) {
        MusicDeviceMIDIEvent(gMidiSynth, status, d1, d2, 0);
    }
}

void sysMidiAllNotesOff() {
    if (!gMidiSynth) return;
    for (uint8_t ch = 0; ch < 16; ++ch) {
        MusicDeviceMIDIEvent(gMidiSynth, static_cast<uint32_t>(0xB0 | ch), 120, 0, 0);
        MusicDeviceMIDIEvent(gMidiSynth, static_cast<uint32_t>(0xB0 | ch), 123, 0, 0);
    }
}
#else
bool sysMidiInit() { return false; }
void sysMidiShutdown() {}
void sysMidiSend(uint8_t, uint8_t, uint8_t) {}
void sysMidiAllNotesOff() {}
#endif

// ============================================================================
// File & Storage I/O backend (POSIX/Desktop filesystem)
// ============================================================================

struct SysFile {
    FILE* handle = nullptr;
};

SysFile* sysFileOpen(const char* path, SysFileMode mode) {
    if (!path) return nullptr;
    if (mode == SysFileMode::Write) {
        std::error_code ec;
        std::filesystem::path parent = std::filesystem::path(path).parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    }
    const char* fmode = (mode == SysFileMode::Write) ? "wb" : "rb";
    FILE* fp = std::fopen(path, fmode);
    if (!fp) return nullptr;
    SysFile* sf = new SysFile();
    sf->handle = fp;
    return sf;
}

void sysFileClose(SysFile* file) {
    if (!file) return;
    if (file->handle) std::fclose(file->handle);
    delete file;
}

size_t sysFileRead(SysFile* file, void* dst, size_t bytes) {
    if (!file || !file->handle || !dst || bytes == 0) return 0;
    return std::fread(dst, 1, bytes, file->handle);
}

size_t sysFileWrite(SysFile* file, const void* src, size_t bytes) {
    if (!file || !file->handle || !src || bytes == 0) return 0;
    return std::fwrite(src, 1, bytes, file->handle);
}

bool sysFileSeek(SysFile* file, int64_t offset, SysSeekOrigin origin) {
    if (!file || !file->handle) return false;
    int whence = SEEK_SET;
    if (origin == SysSeekOrigin::Cur) whence = SEEK_CUR;
    else if (origin == SysSeekOrigin::End) whence = SEEK_END;
    return std::fseek(file->handle, static_cast<long>(offset), whence) == 0;
}

int64_t sysFileTell(SysFile* file) {
    if (!file || !file->handle) return -1;
    return static_cast<int64_t>(std::ftell(file->handle));
}

bool sysFileSize(const char* path, uint64_t& outSize) {
    if (!path) return false;
    std::error_code ec;
    auto sz = std::filesystem::file_size(path, ec);
    if (ec) return false;
    outSize = static_cast<uint64_t>(sz);
    return true;
}

bool sysDirEnsure(const char* dirPath) {
    if (!dirPath) return false;
    std::error_code ec;
    std::filesystem::create_directories(dirPath, ec);
    return !ec;
}

bool sysDirEnumerateFiles(const char* dirPath, SysDirCallback callback, void* userdata) {
    if (!dirPath || !callback) return false;
    std::error_code ec;
    std::filesystem::path dir(dirPath);
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) return false;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.is_regular_file(ec)) {
            std::string full = entry.path().string();
            std::string name = entry.path().filename().string();
            uint64_t sz = static_cast<uint64_t>(entry.file_size(ec));
            if (!ec) callback(userdata, full.c_str(), name.c_str(), sz);
        }
    }
    return true;
}
