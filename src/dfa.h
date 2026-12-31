#pragma once
#include "audio.h"
#include "d3gr.h"
#include "res.h"
#include "vfs.h"
#include "video.h"
#include <cstdint>
#include <string>
#include <vector>

// DFIA (.DFA) animation + .ACT audio/subtitle script player (0x3854c, 0x3829c, 0x37f84)
class DfaPlayer {
public:
    bool open(const Vfs& vfs, ResourceManager* res, Audio* audio, const std::string& filename);
    void close();

    bool isOpen() const { return _open; }
    bool isFinished() const { return _finished; }
    uint16_t width() const { return _width; }
    uint16_t height() const { return _height; }
    uint16_t numFrames() const { return _numFrames; }
    uint16_t currentFrame() const { return _curFrame; }
    uint32_t frameDelayMs() const { return _delayMs; }

    // Advance one frame and decode into internal framebuffer + apply palette/audio/subtitles
    bool stepFrame(Video& video);

    // Blit current DFA framebuffer + optional subtitles onto Video
    void render(Video& video, const D3GR* subtitleFont = nullptr) const;

private:
    void parseAct(const std::vector<uint8_t>& actData);
    void runActFrame(int frameIdx);

    static void decodeChunk3(const uint8_t* src, size_t len, uint8_t* fb, size_t fbSize);
    static void decodeChunk4(const uint8_t* src, size_t len, uint8_t* fb, size_t fbSize, uint16_t w);
    static void decodeChunk5(const uint8_t* src, size_t len, uint8_t* fb, size_t fbSize, uint16_t w);
    static void decodeChunk6(const uint8_t* src, size_t len, uint8_t* fb, size_t fbSize);
    static void decodeChunk7(const uint8_t* src, size_t len, uint8_t* fb, size_t fbSize);

    bool _open = false;
    bool _finished = false;
    ResourceManager* _res = nullptr;
    Audio* _audio = nullptr;

    std::vector<uint8_t> _data;
    size_t _pos = 0;

    uint16_t _numFrames = 0;
    uint16_t _curFrame = 0;
    uint16_t _width = 320;
    uint16_t _height = 200;
    uint32_t _delayMs = 100;
    uint32_t _loopOffset = 0x80;

    std::vector<uint8_t> _fb;
    uint8_t _pendingPal[256 * 3] = {};
    bool _palDirty = false;

    struct ActCmd { int16_t cmd; int16_t param; };
    std::vector<std::vector<ActCmd>> _actFrames;
    std::vector<std::string> _subtitleLines;
};
