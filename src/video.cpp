#include "video.h"
#include <algorithm>
#include <cmath>
#include <cstring>

Video::~Video() {
    shutdown();
}

bool Video::init(const std::string& title, int scale) {
    if (!sysVideoInit(title.c_str(), SCREEN_W, SCREEN_H, 240, scale)) {
        return false;
    }
    _initialized = true;

    // Initialize identity shade table 7
    for (int i = 0; i < 256; ++i) _shade[7][i] = static_cast<uint8_t>(i);
    clear(0);
    return true;
}

void Video::shutdown() {
    if (_initialized) {
        sysVideoShutdown();
        _initialized = false;
    }
}

void Video::clear(uint8_t color) {
    std::memset(_fb, color, sizeof(_fb));
    clearRgbOverlay();
}

void Video::clearRgbOverlay() {
    if (_hasRgbOverlay) {
        std::memset(_rgbOverlay, 0, sizeof(_rgbOverlay));
        _hasRgbOverlay = false;
    }
}

void Video::setRgbPixel(int x, int y, uint32_t rgba) {
    if (x < _clipX1 || x >= _clipX2 || y < _clipY1 || y >= _clipY2) return;
    _rgbOverlay[y * SCREEN_W + x] = rgba;
    if (rgba != 0) _hasRgbOverlay = true;
}

void Video::setClip(int x1, int y1, int x2, int y2) {
    _clipX1 = std::clamp(x1, 0, SCREEN_W);
    _clipY1 = std::clamp(y1, 0, SCREEN_H);
    _clipX2 = std::clamp(x2, 0, SCREEN_W);
    _clipY2 = std::clamp(y2, 0, SCREEN_H);
}

void Video::resetClip() {
    _clipX1 = 0; _clipY1 = 0; _clipX2 = SCREEN_W; _clipY2 = SCREEN_H;
}

void Video::setPalette(const uint8_t* rgb6, int startIdx, int count) {
    if (!rgb6 || startIdx < 0 || count <= 0) return;
    int end = std::min(256, startIdx + count);
    for (int i = startIdx; i < end; ++i) {
        int s = (i - startIdx) * 3;
        _basePal[i * 3 + 0] = std::min<uint8_t>(63, rgb6[s + 0]);
        _basePal[i * 3 + 1] = std::min<uint8_t>(63, rgb6[s + 1]);
        _basePal[i * 3 + 2] = std::min<uint8_t>(63, rgb6[s + 2]);
    }
    applyBrightness();
    _shadeDirty = true; // Lazy rebuild: avoids 500k-iter stall during DFA palette updates!
}

void Video::setPaletteFromD3GR(const D3GR& gr) {
    if (gr.palette().present) {
        setPalette(gr.palette().rgb.data(), gr.palette().startIndex, gr.palette().count);
    }
}

void Video::setPalette8(const uint8_t* rgb8, int startIdx, int count) {
    if (!rgb8 || startIdx < 0 || count <= 0) return;
    int end = std::min(256, startIdx + count);
    for (int i = startIdx; i < end; ++i) {
        int s = (i - startIdx) * 3;
        _basePal[i * 3 + 0] = rgb8[s + 0] >> 2;
        _basePal[i * 3 + 1] = rgb8[s + 1] >> 2;
        _basePal[i * 3 + 2] = rgb8[s + 2] >> 2;
    }
    applyBrightness();
    _shadeDirty = true;
}

void Video::setFogColorIndex(uint8_t idx) {
    _fogIdx = idx;
    _shadeDirty = true;
}

void Video::setBrightness(int8_t gamma) {
    _brightness = gamma;
    applyBrightness();
    _shadeDirty = true;
}

void Video::applyBrightness() {
    int g = std::max<int>(_brightness, -35);
    for (int i = 0; i < 256; ++i) {
        int r = _basePal[i * 3 + 0];
        int gr = _basePal[i * 3 + 1];
        int b = _basePal[i * 3 + 2];
        if (g < 0) {
            r  = (r  * (g + 40)) / 40;
            gr = (gr * (g + 40)) / 40;
            b  = (b  * (g + 40)) / 40;
        } else if (g > 0) {
            int minHeadroom = std::min({63 - r, 63 - gr, 63 - b});
            int adj = (minHeadroom * (g / 2)) / 40;
            r += adj; gr += adj; b += adj;
        }
        _activePal[i * 3 + 0] = static_cast<uint8_t>(std::clamp(r, 0, 63));
        _activePal[i * 3 + 1] = static_cast<uint8_t>(std::clamp(gr, 0, 63));
        _activePal[i * 3 + 2] = static_cast<uint8_t>(std::clamp(b, 0, 63));
    }
}

uint8_t Video::findNearestL1(int r, int g, int b, int startIdx, int endIdx) const {
    int bestDist = 10000;
    uint8_t bestIdx = 1;
    auto checkRange = [&](int lo, int hi) {
        for (int c = lo; c < hi; ++c) {
            int dr = std::abs(r - static_cast<int>(_activePal[c * 3 + 0]));
            int dg = std::abs(g - static_cast<int>(_activePal[c * 3 + 1]));
            int db = std::abs(b - static_cast<int>(_activePal[c * 3 + 2]));
            int d = dr + dg + db;
            if (d < bestDist) {
                bestDist = d;
                bestIdx = static_cast<uint8_t>(c);
            }
        }
    };
    checkRange(1, 144);
    checkRange(std::max(startIdx, 144), endIdx);
    return bestIdx;
}

void Video::rebuildShadeTables(int startIdx, int endIdx) const {
    startIdx = std::clamp(startIdx, 0, 256);
    endIdx = std::clamp(endIdx, 0, 256);
    int fogR = _activePal[_fogIdx * 3 + 0];
    int fogG = _activePal[_fogIdx * 3 + 1];
    int fogB = _activePal[_fogIdx * 3 + 2];

    for (int s = 0; s <= 6; ++s) {
        for (int i = startIdx; i < endIdx; ++i) {
            int r = (_activePal[i * 3 + 0] * (s + 1)) / 8 + (fogR * (7 - s)) / 8;
            int g = (_activePal[i * 3 + 1] * (s + 1)) / 8 + (fogG * (7 - s)) / 8;
            int b = (_activePal[i * 3 + 2] * (s + 1)) / 8 + (fogB * (7 - s)) / 8;
            _shade[s][i] = findNearestL1(r, g, b, startIdx, endIdx);
        }
        _shade[s][0] = 0;
    }

    for (int i = 0; i < 256; ++i) _shade[7][i] = static_cast<uint8_t>(i);

    for (int i = std::max(startIdx, 1); i < endIdx; ++i) {
        int lum = ((30 * _activePal[i * 3 + 0] + 59 * _activePal[i * 3 + 1] + 11 * _activePal[i * 3 + 2]) / 100) / 4;
        _shade[8][i]  = static_cast<uint8_t>(lum);
        _shade[9][i]  = static_cast<uint8_t>(lum + 0x60);
        _shade[10][i] = static_cast<uint8_t>(((lum * 10 + 8) / 16) + 0x7B);
        _shade[11][i] = static_cast<uint8_t>(lum + 0x50);
    }
    for (int t = 8; t <= 11; ++t) _shade[t][0] = 0;
    _shadeDirty = false;
}

const uint8_t* Video::shadeTable(int level) const {
    if (level == 7 || level < 0 || level > 12) return _shade[7];
    if (_shadeDirty) rebuildShadeTables(0, 256);
    return _shade[level];
}

void Video::putPixel(int x, int y, uint8_t color) {
    if (x >= _clipX1 && x < _clipX2 && y >= _clipY1 && y < _clipY2) {
        int idx = y * SCREEN_W + x;
        _fb[idx] = color;
        if (_hasRgbOverlay) _rgbOverlay[idx] = 0;
    }
}

void Video::fillRect(int x, int y, int w, int h, uint8_t color) {
    int x1 = std::max(x, _clipX1);
    int y1 = std::max(y, _clipY1);
    int x2 = std::min(x + w, _clipX2);
    int y2 = std::min(y + h, _clipY2);
    if (x1 >= x2 || y1 >= y2) return;
    for (int py = y1; py < y2; ++py) {
        std::memset(_fb + py * SCREEN_W + x1, color, static_cast<size_t>(x2 - x1));
        if (_hasRgbOverlay) {
            std::memset(_rgbOverlay + py * SCREEN_W + x1, 0, static_cast<size_t>(x2 - x1) * sizeof(uint32_t));
        }
    }
}

void Video::drawRect(int x, int y, int w, int h, uint8_t color) {
    if (w <= 0 || h <= 0) return;
    for (int px = x; px < x + w; ++px) {
        putPixel(px, y, color);
        putPixel(px, y + h - 1, color);
    }
    for (int py = y; py < y + h; ++py) {
        putPixel(x, py, color);
        putPixel(x + w - 1, py, color);
    }
}

void Video::blitFrame(const D3GRFrame& frame, int x, int y, uint32_t flags, int shadeLevel) {
    if ((frame.flags & D3GR::FRAME_EMPTY) || frame.pixels.empty()) return;
    int w = frame.width;
    int h = frame.height;
    bool flipH = (flags & BLIT_FLIP_H) != 0;
    bool opaque = (flags & BLIT_OPAQUE) != 0;
    // In ANVIL.EXE (0x10efc), horizontal flip mirrors the frame's base xOffset across 320px, then applies x
    int dstX = flipH ? (SCREEN_W - frame.xOffset - w + x) : (frame.xOffset + x);
    int dstY = y + frame.yOffset;
    const uint8_t* lut = shadeTable(shadeLevel);

    for (int sy = 0; sy < h; ++sy) {
        int py = dstY + sy;
        if (py < _clipY1 || py >= _clipY2) continue;
        const uint8_t* srcRow = frame.pixels.data() + sy * w;
        uint8_t* dstRow = _fb + py * SCREEN_W;
        uint32_t* ovRow = _hasRgbOverlay ? (_rgbOverlay + py * SCREEN_W) : nullptr;
        for (int sx = 0; sx < w; ++sx) {
            int px = dstX + (flipH ? (w - 1 - sx) : sx);
            if (px < _clipX1 || px >= _clipX2) continue;
            uint8_t c = srcRow[sx];
            if (opaque || c != 0) {
                dstRow[px] = lut[c];
                if (ovRow) ovRow[px] = 0;
            }
        }
    }
}

void Video::blitFrameScaled(const D3GRFrame& frame, int x, int y,
                            int32_t scaleX_fp16, int32_t scaleY_fp16,
                            uint32_t flags, int shadeLevel, const D3GRPalette* overridePal) {
    if ((frame.flags & D3GR::FRAME_EMPTY) || frame.pixels.empty()) return;
    if (scaleX_fp16 <= 0 || scaleY_fp16 <= 0) return;

    // Exact ANVIL.EXE (0x10f15..0x10f94) divisor scaling:
    // scaleX_fp16 / scaleY_fp16 are 16.16 source-pixels-per-dest-pixel (0x10000 = 1x, 0x20000 = 0.5x)
    int dstW = static_cast<int>((static_cast<int64_t>(frame.width)   << 16) / scaleX_fp16);
    int dstH = static_cast<int>((static_cast<int64_t>(frame.height)  << 16) / scaleY_fp16);
    if (dstW <= 0 || dstH <= 0) return;

    int offX = static_cast<int>((static_cast<int64_t>(frame.xOffset) << 16) / scaleX_fp16);
    int offY = static_cast<int>((static_cast<int64_t>(frame.yOffset) << 16) / scaleY_fp16);

    bool flipH = (flags & BLIT_FLIP_H) != 0;
    bool opaque = (flags & BLIT_OPAQUE) != 0;
    // Exact 0x10f76: if flipH, mirror across 320px width then add x
    int dstX = flipH ? (x + (SCREEN_W - offX - dstW)) : (x + offX);
    int dstY = y + offY;

    const uint8_t* lut = shadeTable(shadeLevel);
    bool useOverride = (overridePal && overridePal->present && overridePal->count > 0);
    uint32_t ovLut[256] = {};
    if (useOverride) {
        if (!_hasRgbOverlay) {
            std::memset(_rgbOverlay, 0, sizeof(_rgbOverlay));
            _hasRgbOverlay = true;
        }
        int s = std::clamp(shadeLevel, 0, 7);
        int fogR = _activePal[_fogIdx * 3 + 0];
        int fogG = _activePal[_fogIdx * 3 + 1];
        int fogB = _activePal[_fogIdx * 3 + 2];
        int pStart = overridePal->startIndex;
        int pEnd = std::min(256, pStart + static_cast<int>(overridePal->count));
        for (int i = pStart; i < pEnd; ++i) {
            int off = (i - pStart) * 3;
            int r6 = std::min<int>(63, overridePal->rgb[off + 0]);
            int g6 = std::min<int>(63, overridePal->rgb[off + 1]);
            int b6 = std::min<int>(63, overridePal->rgb[off + 2]);
            if (s < 7) {
                r6 = (r6 * (s + 1)) / 8 + (fogR * (7 - s)) / 8;
                g6 = (g6 * (s + 1)) / 8 + (fogG * (7 - s)) / 8;
                b6 = (b6 * (s + 1)) / 8 + (fogB * (7 - s)) / 8;
            }
            uint8_t r8 = static_cast<uint8_t>((r6 << 2) | (r6 >> 4));
            uint8_t g8 = static_cast<uint8_t>((g6 << 2) | (g6 >> 4));
            uint8_t b8 = static_cast<uint8_t>((b6 << 2) | (b6 >> 4));
            ovLut[i] = 0xFF000000u | (static_cast<uint32_t>(r8) << 16) | (static_cast<uint32_t>(g8) << 8) | b8;
        }
    }

    for (int dy = 0; dy < dstH; ++dy) {
        int py = dstY + dy;
        if (py < _clipY1 || py >= _clipY2) continue;
        int sy = static_cast<int>((static_cast<int64_t>(dy) * scaleY_fp16) >> 16);
        if (sy >= frame.height) sy = frame.height - 1;
        const uint8_t* srcRow = frame.pixels.data() + sy * frame.width;
        uint8_t* dstRow = _fb + py * SCREEN_W;
        uint32_t* ovRow = _hasRgbOverlay ? (_rgbOverlay + py * SCREEN_W) : nullptr;

        for (int dx = 0; dx < dstW; ++dx) {
            int px = dstX + (flipH ? (dstW - 1 - dx) : dx);
            if (px < _clipX1 || px >= _clipX2) continue;
            int sx = static_cast<int>((static_cast<int64_t>(dx) * scaleX_fp16) >> 16);
            if (sx >= frame.width) sx = frame.width - 1;
            uint8_t c = srcRow[sx];
            if (opaque || c != 0) {
                dstRow[px] = lut[c];
                if (ovRow) ovRow[px] = useOverride ? ovLut[c] : 0;
            }
        }
    }
}

static unsigned char mapCp437ToAscii(unsigned char ch) {
    if (ch < 128) return ch;
    switch (ch) {
        case 0x80: return 'C'; // Ç
        case 0x81: return 'u'; // ü
        case 0x82: return 'e'; // é
        case 0x83: return 'a'; // â
        case 0x84: return 'a'; // ä
        case 0x85: return 'a'; // à
        case 0x87: return 'c'; // ç
        case 0x88: return 'e'; // ê
        case 0x89: return 'e'; // ë
        case 0x8A: return 'e'; // è
        case 0x8B: return 'i'; // ï
        case 0x8C: return 'i'; // î
        case 0x8D: return 'i'; // ì
        case 0x8E: return 'A'; // Ä
        case 0x90: return 'E'; // É
        case 0x93: return 'o'; // ô
        case 0x94: return 'o'; // ö
        case 0x96: return 'u'; // û
        case 0x97: return 'u'; // ù
        default: return ' ';
    }
}

void Video::drawText(const D3GR& font, int x, int y, const std::string& text, int shadeLevel) {
    int cx = x;
    int overlap = font.fontOverlap();
    D3GRFrame f;
    for (unsigned char raw : text) {
        unsigned char ch = mapCp437ToAscii(raw);
        if (ch >= font.numFrames()) continue;
        if (font.decodeFrame(ch, f)) {
            blitFrame(f, cx, y, 0, shadeLevel);
            cx += f.xOffset + f.width - overlap;
        }
    }
}

int Video::measureText(const D3GR& font, const std::string& text) const {
    int w = 0;
    int overlap = font.fontOverlap();
    D3GRFrame f;
    for (unsigned char raw : text) {
        unsigned char ch = mapCp437ToAscii(raw);
        if (ch >= font.numFrames()) continue;
        if (font.decodeFrame(ch, f)) {
            w += f.xOffset + f.width - overlap;
        }
    }
    return w;
}

void Video::present() {
    if (!_initialized) return;
    // Expand 6-bit VGA (0..63) to 8-bit ARGB8888
    uint32_t lut[256];
    for (int i = 0; i < 256; ++i) {
        uint8_t r = static_cast<uint8_t>((_activePal[i * 3 + 0] << 2) | (_activePal[i * 3 + 0] >> 4));
        uint8_t g = static_cast<uint8_t>((_activePal[i * 3 + 1] << 2) | (_activePal[i * 3 + 1] >> 4));
        uint8_t b = static_cast<uint8_t>((_activePal[i * 3 + 2] << 2) | (_activePal[i * 3 + 2] >> 4));
        lut[i] = 0xFF000000u | (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | b;
    }
    for (int i = 0; i < SCREEN_W * SCREEN_H; ++i) {
        _rgba[i] = (_hasRgbOverlay && _rgbOverlay[i] != 0) ? _rgbOverlay[i] : lut[_fb[i]];
    }
    sysVideoPresentARGB(_rgba, SCREEN_W, SCREEN_H);
}

void Video::toggleFullscreen() {
    sysVideoToggleFullscreen();
}

bool Video::savePpm(const std::string& path) const {
    SysFile* f = sysFileOpen(path.c_str(), SysFileMode::Write);
    if (!f) return false;
    char hdr[64];
    int hdrLen = std::snprintf(hdr, sizeof(hdr), "P6\n%d %d\n255\n", SCREEN_W, SCREEN_H);
    if (hdrLen > 0) sysFileWrite(f, hdr, static_cast<size_t>(hdrLen));
    uint8_t row[SCREEN_W * 3];
    for (int y = 0; y < SCREEN_H; ++y) {
        for (int x = 0; x < SCREEN_W; ++x) {
            int p = y * SCREEN_W + x;
            if (_hasRgbOverlay && _rgbOverlay[p] != 0) {
                uint32_t c = _rgbOverlay[p];
                row[x * 3 + 0] = static_cast<uint8_t>((c >> 16) & 0xFF);
                row[x * 3 + 1] = static_cast<uint8_t>((c >> 8) & 0xFF);
                row[x * 3 + 2] = static_cast<uint8_t>(c & 0xFF);
            } else {
                uint8_t idx = _fb[p];
                row[x * 3 + 0] = static_cast<uint8_t>((_activePal[idx * 3 + 0] << 2) | (_activePal[idx * 3 + 0] >> 4));
                row[x * 3 + 1] = static_cast<uint8_t>((_activePal[idx * 3 + 1] << 2) | (_activePal[idx * 3 + 1] >> 4));
                row[x * 3 + 2] = static_cast<uint8_t>((_activePal[idx * 3 + 2] << 2) | (_activePal[idx * 3 + 2] >> 4));
            }
        }
        sysFileWrite(f, row, sizeof(row));
    }
    sysFileClose(f);
    return true;
}
