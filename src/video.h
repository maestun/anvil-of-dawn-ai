#pragma once
#include "d3gr.h"
#include "sys/sys.h"
#include <cstdint>
#include <string>

// 320x200 8-bit palettized software renderer + platform-agnostic sys display layer
class Video {
public:
    static constexpr int SCREEN_W = 320;
    static constexpr int SCREEN_H = 200;

    // Blit flags matching ANVIL.EXE (0x10ea0)
    static constexpr uint32_t BLIT_FLIP_H  = 0x02;
    static constexpr uint32_t BLIT_OPAQUE  = 0x04;

    Video() = default;
    ~Video();

    bool init(const std::string& title, int scale = 3);
    void shutdown();

    // Framebuffer access (320x200 indexed 8-bit)
    uint8_t* fb() { return _fb; }
    const uint8_t* fb() const { return _fb; }
    uint32_t* rgbOverlay() { return _rgbOverlay; }
    const uint32_t* rgbOverlay() const { return _rgbOverlay; }
    bool hasRgbOverlay() const { return _hasRgbOverlay; }
    void setHasRgbOverlay(bool v) { _hasRgbOverlay = v; }
    void clearRgbOverlay();
    void setRgbPixel(int x, int y, uint32_t rgba);
    const uint8_t* palette() const { return _activePal; }
    void clear(uint8_t color = 0);
    void setClip(int x1, int y1, int x2, int y2);
    void resetClip();

    // Palette (6-bit VGA 0..63 RGB)
    void setPalette(const uint8_t* rgb6, int startIdx, int count);
    void setPaletteFromD3GR(const D3GR& gr);
    void setPalette8(const uint8_t* rgb8, int startIdx, int count);
    void setFogColorIndex(uint8_t idx);
    void setBrightness(int8_t gamma);
    void rebuildShadeTables(int startIdx = 0, int endIdx = 256) const;
    const uint8_t* shadeTable(int level) const; // 0..12 (7 = identity)

    // Drawing primitives
    void fillRect(int x, int y, int w, int h, uint8_t color);
    void drawRect(int x, int y, int w, int h, uint8_t color);
    void putPixel(int x, int y, uint8_t color);

    // D3GR frame blitting (unscaled and 16.16 fixed-point scaled, with shade table)
    void blitFrame(const D3GRFrame& frame, int x, int y, uint32_t flags = 0, int shadeLevel = 7);
    void blitFrameScaled(const D3GRFrame& frame, int x, int y, int32_t scaleX_fp16, int32_t scaleY_fp16,
                         uint32_t flags = 0, int shadeLevel = 7, const D3GRPalette* overridePal = nullptr);

    // Font rendering using D3GR font (RES.001 entries 0..4)
    void drawText(const D3GR& font, int x, int y, const std::string& text, int shadeLevel = 7);
    int measureText(const D3GR& font, const std::string& text) const;

    // Present 320x200 palettized framebuffer via sys backend
    void present();
    void toggleFullscreen();
    bool savePpm(const std::string& path) const;

private:
    void applyBrightness();
    uint8_t findNearestL1(int r, int g, int b, int startIdx, int endIdx) const;

    bool _initialized = false;

    uint8_t _fb[SCREEN_W * SCREEN_H] = {};
    uint32_t _rgba[SCREEN_W * SCREEN_H] = {};
    uint32_t _rgbOverlay[SCREEN_W * SCREEN_H] = {};
    bool _hasRgbOverlay = false;

    uint8_t _basePal[256 * 3] = {};   // 6-bit VGA (0..63)
    uint8_t _activePal[256 * 3] = {}; // After brightness/gamma (0..63)
    mutable uint8_t _shade[13][256] = {};
    mutable bool _shadeDirty = true;
    uint8_t _fogIdx = 0;
    int8_t _brightness = 0;

    int _clipX1 = 0, _clipY1 = 0, _clipX2 = SCREEN_W, _clipY2 = SCREEN_H;
};
