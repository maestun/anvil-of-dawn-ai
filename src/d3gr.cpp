#include "d3gr.h"
#include <cstring>

static uint16_t u16le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

static uint32_t u32le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool D3GR::parse(const uint8_t* data, size_t size) {
    raw_ = nullptr;
    rawSize_ = 0;
    numFrames_ = 0;
    frameOffsets_.clear();
    palette_ = D3GRPalette{};
    hotspots_.clear();

    if (!data || size < 0x1C) return false;
    if (std::memcmp(data, "D3GR", 4) != 0) return false;

    raw_ = data;
    rawSize_ = size;
    flags_ = u32le(data + 0x04);
    frameDataOffset_ = u32le(data + 0x08);
    uint32_t palOff = u32le(data + 0x0C);
    uint32_t hsOff = u32le(data + 0x10);
    numFrames_ = u16le(data + 0x18);

    if (numFrames_ > 0) {
        if (0x1C + static_cast<size_t>(numFrames_) * 4 > size) return false;
        frameOffsets_.resize(numFrames_);
        for (uint16_t i = 0; i < numFrames_; ++i) {
            frameOffsets_[i] = u32le(data + 0x1C + i * 4);
        }
    }

    if ((flags_ & FLAG_PALETTE) && palOff + 4 <= size) {
        uint16_t count = u16le(data + palOff);
        uint8_t startIdx = data[palOff + 2];
        size_t rgbBytes = static_cast<size_t>(count) * 3;
        if (palOff + 4 + rgbBytes <= size) {
            palette_.present = true;
            palette_.count = count;
            palette_.startIndex = startIdx;
            palette_.rgb.assign(data + palOff + 4, data + palOff + 4 + rgbBytes);
        }
    }

    if ((flags_ & FLAG_HOTSPOTS) && hsOff + static_cast<size_t>(numFrames_) * 2 <= size) {
        hotspots_.resize(numFrames_);
        for (uint16_t i = 0; i < numFrames_; ++i) {
            hotspots_[i].x = data[hsOff + i * 2];
            hotspots_[i].y = data[hsOff + i * 2 + 1];
        }
    }

    return true;
}

D3GRHotspot D3GR::hotspot(uint16_t frameIdx) const {
    if (frameIdx < hotspots_.size()) return hotspots_[frameIdx];
    return D3GRHotspot{0, 0};
}

bool D3GR::decompressLZSS(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstCap) {
    if (srcLen < 8) return false;
    uint32_t tokenCount = u32le(src);
    uint32_t initialSkip = u32le(src + 4);
    if (tokenCount == 0) return true;

    const uint8_t* s = src + 8;
    const uint8_t* sEnd = src + srcLen;
    size_t dPos = initialSkip;

    while (tokenCount > 0) {
        if (s + 2 > sEnd) return false;
        uint16_t mask = u16le(s);
        s += 2;

        for (int bit = 0; bit < 16 && tokenCount > 0; ++bit, --tokenCount) {
            if (s + 2 > sEnd) return false;
            uint16_t word = u16le(s);
            s += 2;

            if (mask & (1u << bit)) {
                uint32_t countWords = (word >> 13) + 2;
                uint32_t distBytes = static_cast<uint32_t>(word & 0x1FFFu) << 1;
                if (distBytes > dPos) return false;
                size_t mPos = dPos - distBytes;
                for (uint32_t i = 0; i < countWords; ++i) {
                    if (dPos + 2 > dstCap) return false;
                    dst[dPos]     = dst[mPos];
                    dst[dPos + 1] = dst[mPos + 1];
                    dPos += 2;
                    mPos += 2;
                }
            } else {
                if (dPos + 2 > dstCap) return false;
                dst[dPos]     = static_cast<uint8_t>(word & 0xFFu);
                dst[dPos + 1] = static_cast<uint8_t>(word >> 8);
                dPos += 2;
            }
        }
    }
    return true;
}

bool D3GR::decodeFrame(uint16_t frameIdx, D3GRFrame& out) const {
    out = D3GRFrame{};
    if (!raw_ || frameIdx >= numFrames_) return false;

    size_t off = static_cast<size_t>(frameDataOffset_) + frameOffsets_[frameIdx];
    if (off + 16 > rawSize_) return false;

    const uint8_t* fh = raw_ + off;
    uint32_t frameSize = u32le(fh + 0x00);
    out.flags   = u32le(fh + 0x04);
    out.xOffset = u16le(fh + 0x08);
    out.yOffset = u16le(fh + 0x0A);
    out.height  = u16le(fh + 0x0C);
    out.width   = u16le(fh + 0x0E);

    if (out.flags & FRAME_EMPTY) return true;
    size_t pixelCount = static_cast<size_t>(out.width) * out.height;
    if (pixelCount == 0) return true;

    const uint8_t* payload = fh + 16;
    size_t payloadLen = (frameSize >= 16 && off + frameSize <= rawSize_)
                            ? (frameSize - 16)
                            : (rawSize_ - (off + 16));

    // +1 padding byte for word-aligned LZSS output when pixelCount is odd
    out.pixels.assign(pixelCount + 1, 0);

    if (out.flags & FRAME_COMPRESSED) {
        if (!decompressLZSS(payload, payloadLen, out.pixels.data(), out.pixels.size())) {
            return false;
        }
    } else {
        if (payloadLen < pixelCount) return false;
        std::memcpy(out.pixels.data(), payload, pixelCount);
    }
    out.pixels.resize(pixelCount);
    return true;
}
