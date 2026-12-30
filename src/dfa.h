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

    bool isOpen() const { return open_; }
    bool isFinished() const { return finished_; }
    uint16_t width() const { return width_; }
    uint16_t height() const { return height_; }
    uint16_t numFrames() const { return numFrames_; }
    uint16_t currentFrame() const { return curFrame_; }
    uint32_t frameDelayMs() const { return delayMs_; }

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

    bool open_ = false;
    bool finished_ = false;
    ResourceManager* res_ = nullptr;
    Audio* audio_ = nullptr;

    std::vector<uint8_t> data_;
    size_t pos_ = 0;

    uint16_t numFrames_ = 0;
    uint16_t curFrame_ = 0;
    uint16_t width_ = 320;
    uint16_t height_ = 200;
    uint32_t delayMs_ = 100;
    uint32_t loopOffset_ = 0x80;

    std::vector<uint8_t> fb_;
    uint8_t pendingPal_[256 * 3] = {};
    bool palDirty_ = false;

    struct ActCmd { int16_t cmd; int16_t param; };
    std::vector<std::vector<ActCmd>> actFrames_;
    std::vector<std::string> subtitleLines_;
};
