#include "dfa.h"
#include <algorithm>
#include <cstring>

static uint16_t u16le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

static int16_t s16le(const uint8_t* p) {
    return static_cast<int16_t>(u16le(p));
}

static uint32_t u32le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool DfaPlayer::open(const Vfs& vfs, ResourceManager* res, Audio* audio, const std::string& filename) {
    close();
    res_ = res;
    audio_ = audio;

    if (!vfs.readFile(filename, data_) || data_.size() < 0x80) return false;
    if (std::memcmp(data_.data(), "DFIA", 4) != 0) return false;

    numFrames_  = u16le(data_.data() + 0x06);
    width_      = u16le(data_.data() + 0x08);
    height_     = u16le(data_.data() + 0x0A);
    delayMs_    = u32le(data_.data() + 0x0C);
    loopOffset_ = u32le(data_.data() + 0x10);

    // Original player sets 10 fps (100 ms/frame) if delay is 0 or default
    if (delayMs_ == 0 || delayMs_ > 1000) delayMs_ = 100;
    if (width_ == 0) width_ = 320;
    if (height_ == 0) height_ = 200;

    fb_.assign(static_cast<size_t>(width_) * height_ + 4, 0);
    pos_ = 0x80;
    curFrame_ = 0;
    palDirty_ = false;
    finished_ = (numFrames_ == 0);
    open_ = true;

    // Try to load companion .ACT file
    std::string actName = filename;
    auto dot = actName.rfind('.');
    if (dot != std::string::npos) actName.resize(dot);
    actName += ".ACT";
    std::vector<uint8_t> actBuf;
    if (vfs.readFile(actName, actBuf)) {
        parseAct(actBuf);
    }

    return true;
}

void DfaPlayer::close() {
    open_ = false;
    finished_ = true;
    data_.clear();
    fb_.clear();
    actFrames_.clear();
    subtitleLines_.clear();
    pos_ = 0;
    curFrame_ = 0;
}

void DfaPlayer::parseAct(const std::vector<uint8_t>& actData) {
    actFrames_.clear();
    size_t nWords = actData.size() / 2;
    size_t idx = 0;
    auto nextWord = [&]() -> int16_t {
        if (idx >= nWords) return -1;
        int16_t w = s16le(actData.data() + idx * 2);
        ++idx;
        return w;
    };

    // 1. Preload speech IDs until -1
    while (idx < nWords && nextWord() != -1) {}
    // 2. Preload SFX IDs until -1
    while (idx < nWords && nextWord() != -1) {}
    // 3. Per-frame command lists
    while (idx < nWords) {
        std::vector<ActCmd> cmds;
        while (idx < nWords) {
            int16_t cmd = nextWord();
            if (cmd == -1) break;
            if (idx >= nWords) break;
            int16_t param = nextWord();
            cmds.push_back(ActCmd{cmd, param});
        }
        actFrames_.push_back(std::move(cmds));
    }
}

void DfaPlayer::runActFrame(int frameIdx) {
    if (frameIdx < 0 || static_cast<size_t>(frameIdx) >= actFrames_.size()) return;
    for (const auto& c : actFrames_[frameIdx]) {
        if (c.cmd == -52) { // SFX (RES.009 entry param + 284)
            if (audio_ && res_) {
                bool loop = (c.param >= 1000);
                uint16_t idx = static_cast<uint16_t>((c.param % 1000) + 284);
                if (const auto* pcm = res_->get(9, idx)) {
                    if (loop) {
                        audio_->toggleLoopPcm(idx, pcm->data(), pcm->size(), 1.0f);
                    } else {
                        audio_->playPcm(pcm->data(), pcm->size(), false, 1.0f, idx);
                    }
                }
            }
        } else if (c.cmd == -51) { // Music (RES.008)
            if (audio_) {
                if (c.param == -3 || c.param == -4) {
                    audio_->stopMusic();
                } else if (c.param >= 0 && res_) {
                    uint16_t idx = static_cast<uint16_t>(c.param + 34); // GM arrangement
                    const auto* hmp = res_->get(8, idx);
                    if (!hmp) hmp = res_->get(8, static_cast<uint16_t>(c.param));
                    if (hmp) audio_->playHmp(hmp->data(), hmp->size(), true);
                }
            }
        } else if (c.cmd == -50) { // Speech + Subtitle
            if (c.param == -2) {
                subtitleLines_.clear();
            } else if (c.param >= 0) {
                if (audio_ && res_) {
                    uint16_t sIdx = static_cast<uint16_t>(c.param + 161);
                    if (const auto* pcm = res_->get(7, sIdx)) {
                        audio_->playSpeech(pcm->data(), pcm->size(), 1.0f);
                    }
                }
                if (res_) {
                    std::string s = res_->getString(static_cast<uint16_t>(c.param + 121));
                    subtitleLines_.clear();
                    size_t start = 0;
                    while (start < s.size() && subtitleLines_.size() < 5) {
                        size_t at = s.find('@', start);
                        if (at == std::string::npos) {
                            subtitleLines_.push_back(s.substr(start));
                            break;
                        }
                        subtitleLines_.push_back(s.substr(start, at - start));
                        start = at + 1;
                    }
                }
            }
        }
    }
}

bool DfaPlayer::stepFrame(Video& video) {
    if (!open_ || finished_) return false;
    if (curFrame_ >= numFrames_ || pos_ + 12 > data_.size()) {
        finished_ = true;
        return false;
    }

    runActFrame(curFrame_);

    size_t fbSize = static_cast<size_t>(width_) * height_;

    while (pos_ + 12 <= data_.size()) {
        uint32_t dataSize  = u32le(data_.data() + pos_ + 4);
        uint16_t chunkType = u16le(data_.data() + pos_ + 8);
        pos_ += 12;

        if (pos_ + dataSize > data_.size()) {
            finished_ = true;
            return false;
        }
        const uint8_t* src = data_.data() + pos_;
        pos_ += dataSize;

        if (chunkType == 0) {
            break; // End of frame
        }

        switch (chunkType) {
            case 1: // 256-color 6-bit VGA palette
                if (dataSize >= 768) {
                    std::memcpy(pendingPal_, src, 768);
                    palDirty_ = true;
                }
                break;
            case 2: // Raw frame
                std::memcpy(fb_.data(), src, std::min<size_t>(dataSize, fbSize));
                break;
            case 3:
                decodeChunk3(src, dataSize, fb_.data(), fb_.size());
                break;
            case 4:
                decodeChunk4(src, dataSize, fb_.data(), fbSize, width_);
                break;
            case 5:
                decodeChunk5(src, dataSize, fb_.data(), fbSize, width_);
                break;
            case 6:
                decodeChunk6(src, dataSize, fb_.data(), fbSize);
                break;
            case 7:
                decodeChunk7(src, dataSize, fb_.data(), fb_.size());
                break;
            case 8: // Solid fill
                if (dataSize >= 1) std::memset(fb_.data(), src[0], fbSize);
                break;
            default:
                break;
        }
    }

    if (palDirty_) {
        video.setPalette(pendingPal_, 0, 256);
        palDirty_ = false;
    }

    ++curFrame_;
    return true;
}

void DfaPlayer::render(Video& video, const D3GR* subtitleFont) const {
    if (!open_) return;
    int copyW = std::min<int>(width_, Video::SCREEN_W);
    int copyH = std::min<int>(height_, Video::SCREEN_H);
    int offX = (Video::SCREEN_W - copyW) / 2;
    int offY = (Video::SCREEN_H - copyH) / 2;
    uint8_t* dst = video.fb();
    for (int y = 0; y < copyH; ++y) {
        std::memcpy(dst + (offY + y) * Video::SCREEN_W + offX, fb_.data() + y * width_, copyW);
    }

    if (subtitleFont && !subtitleLines_.empty()) {
        int y = 133;
        for (const auto& line : subtitleLines_) {
            int tw = video.measureText(*subtitleFont, line);
            int tx = (Video::SCREEN_W - tw) / 2;
            // Subtle dark drop shadow (shade 0) for legibility over any DFA palette
            video.drawText(*subtitleFont, tx + 1, y + 1, line, 0);
            video.drawText(*subtitleFont, tx, y, line, 7);
            y += 13;
        }
    }
}

void DfaPlayer::decodeChunk3(const uint8_t* src, size_t len, uint8_t* fb, size_t fbSize) {
    D3GR::decompressLZSS(src, len, fb, fbSize);
}

void DfaPlayer::decodeChunk4(const uint8_t* src, size_t len, uint8_t* fb, size_t fbSize, uint16_t width) {
    if (len < 4) return;
    const uint8_t* end = src + len;
    uint16_t skipLines = u16le(src); src += 2;
    uint16_t numLines  = u16le(src); src += 2;
    size_t lineOff = static_cast<size_t>(skipLines) * width;

    for (uint16_t y = 0; y < numLines && src < end; ++y, lineOff += width) {
        uint8_t packets = *src++;
        size_t dstOff = lineOff;
        for (uint8_t p = 0; p < packets && src + 2 <= end; ++p) {
            dstOff += *src++;
            int8_t cnt = static_cast<int8_t>(*src++);
            if (cnt >= 0) {
                size_t n = static_cast<size_t>(cnt);
                if (src + n > end) return;
                if (dstOff + n <= fbSize) std::memcpy(fb + dstOff, src, n);
                dstOff += n; src += n;
            } else {
                size_t n = static_cast<size_t>(-cnt);
                if (src >= end) return;
                uint8_t val = *src++;
                if (dstOff + n <= fbSize) std::memset(fb + dstOff, val, n);
                dstOff += n;
            }
        }
    }
}

void DfaPlayer::decodeChunk5(const uint8_t* src, size_t len, uint8_t* fb, size_t fbSize, uint16_t width) {
    if (len < 2) return;
    const uint8_t* end = src + len;
    uint16_t numLines = u16le(src); src += 2;
    size_t lineOff = 0;

    for (uint16_t y = 0; y < numLines && src + 2 <= end; ++y, lineOff += width) {
        uint16_t w = 0;
        for (;;) {
            if (src + 2 > end) return;
            w = u16le(src); src += 2;
            if ((w & 0xC000u) == 0xC000u) {
                uint16_t skip = static_cast<uint16_t>(-static_cast<int16_t>(w));
                lineOff += static_cast<size_t>(skip) * width;
            } else if (w & 0x8000u) {
                if (lineOff + width - 1 < fbSize) fb[lineOff + width - 1] = static_cast<uint8_t>(w & 0xFFu);
                if (src + 2 > end) return;
                w = u16le(src); src += 2;
                break;
            } else {
                break;
            }
        }
        size_t dstOff = lineOff;
        for (uint16_t p = 0; p < w && src + 2 <= end; ++p) {
            dstOff += *src++;
            int8_t cntWords = static_cast<int8_t>(*src++);
            if (cntWords >= 0) {
                size_t nb = static_cast<size_t>(cntWords) * 2;
                if (src + nb > end) return;
                if (dstOff + nb <= fbSize) std::memcpy(fb + dstOff, src, nb);
                dstOff += nb; src += nb;
            } else {
                size_t n = static_cast<size_t>(-cntWords);
                if (src + 2 > end) return;
                uint8_t lo = src[0], hi = src[1]; src += 2;
                for (size_t i = 0; i < n; ++i) {
                    if (dstOff + 2 <= fbSize) { fb[dstOff] = lo; fb[dstOff + 1] = hi; }
                    dstOff += 2;
                }
            }
        }
    }
}

void DfaPlayer::decodeChunk6(const uint8_t* src, size_t len, uint8_t* fb, size_t fbSize) {
    if (len < 4) return;
    const uint8_t* end = src + len;
    uint32_t packets = u32le(src); src += 4;
    size_t dstOff = 0;
    for (uint32_t p = 0; p < packets && src + 2 <= end; ++p) {
        uint8_t copyWords = *src++;
        uint8_t skipWords = *src++;
        dstOff += static_cast<size_t>(skipWords) * 2;
        if (copyWords) {
            size_t nb = static_cast<size_t>(copyWords) * 2;
            if (src + nb > end) return;
            if (dstOff + nb <= fbSize) std::memcpy(fb + dstOff, src, nb);
            dstOff += nb; src += nb;
        }
    }
}

void DfaPlayer::decodeChunk7(const uint8_t* src, size_t len, uint8_t* fb, size_t fbSize) {
    if (len < 2) return;
    const uint8_t* end = src + len;
    uint16_t tokens = u16le(src); src += 2;
    size_t dstOff = 0;

    while (tokens > 0 && src + 2 <= end) {
        uint16_t tags = u16le(src); src += 2;
        for (int i = 0; i < 8 && tokens > 0; ++i, --tokens) {
            uint8_t op = (tags >> (i * 2)) & 3u;
            if (src + 2 > end) return;
            if (op & 1u) {
                uint16_t code = u16le(src); src += 2;
                uint32_t countWords = (code >> 13) + 2;
                uint32_t distBytes = static_cast<uint32_t>(code & 0x1FFFu) << 1;
                if (distBytes > dstOff) return;
                size_t mOff = dstOff - distBytes;
                for (uint32_t j = 0; j < countWords; ++j) {
                    if (dstOff + 2 <= fbSize) {
                        fb[dstOff]     = fb[mOff];
                        fb[dstOff + 1] = fb[mOff + 1];
                    }
                    dstOff += 2; mOff += 2;
                }
            } else if (op == 0) {
                if (dstOff + 2 <= fbSize) {
                    fb[dstOff]     = src[0];
                    fb[dstOff + 1] = src[1];
                }
                dstOff += 2; src += 2;
            } else {
                uint16_t skipBytes = u16le(src); src += 2;
                dstOff += skipBytes;
            }
        }
    }
}
