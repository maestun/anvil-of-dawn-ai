#pragma once
#include <cstdint>
#include <vector>

// D3GR (DreamForge 3D/2D Graphics) container & decoder
struct D3GRPalette {
    bool present = false;
    uint8_t startIndex = 0;
    uint16_t count = 0;
    std::vector<uint8_t> rgb; // count * 3, 6-bit VGA (0..63)
};

struct D3GRHotspot {
    uint8_t x = 0;
    uint8_t y = 0;
};

struct D3GRFrame {
    uint32_t flags = 0;
    uint16_t xOffset = 0;
    uint16_t yOffset = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    std::vector<uint8_t> pixels; // width * height, row-major, 0 = transparent
};

class D3GR {
public:
    static constexpr uint32_t FLAG_HOTSPOTS = 0x00001000u;
    static constexpr uint32_t FLAG_PALETTE  = 0x00002000u;

    static constexpr uint32_t FRAME_EMPTY      = 0x00000001u;
    static constexpr uint32_t FRAME_RAW        = 0x00000002u;
    static constexpr uint32_t FRAME_COMPRESSED = 0x00000004u;

    bool parse(const uint8_t* data, size_t size);
    bool parse(const std::vector<uint8_t>& buf) { return parse(buf.data(), buf.size()); }

    uint16_t numFrames() const { return _numFrames; }
    uint8_t fontOverlap() const { return static_cast<uint8_t>((_flags >> 4) & 0xFu); }
    const D3GRPalette& palette() const { return _palette; }
    D3GRHotspot hotspot(uint16_t frameIdx) const;

    // Decode a single frame (cached or on-demand)
    bool decodeFrame(uint16_t frameIdx, D3GRFrame& out) const;

    // Static 16-bit word LZSS decompressor (0x12d54)
    static bool decompressLZSS(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstCap);

private:
    const uint8_t* _raw = nullptr;
    size_t _rawSize = 0;
    uint32_t _flags = 0;
    uint32_t _frameDataOffset = 0;
    uint16_t _numFrames = 0;
    std::vector<uint32_t> _frameOffsets;
    D3GRPalette _palette;
    std::vector<D3GRHotspot> _hotspots;
};
