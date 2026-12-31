#include "dfa.h"
#include "binary_io.h"
#include <algorithm>
#include <cstring>

using binio::u16le;
using binio::s16le;
using binio::u32le;

bool DfaPlayer::open(const Vfs& vfs, ResourceManager* res, Audio* audio, const std::string& filename) {
    close();
    _res = res;
    _audio = audio;

    if (!vfs.readFile(filename, _data) || _data.size() < 0x80) return false;
    if (std::memcmp(_data.data(), "DFIA", 4) != 0) return false;

    _numFrames  = u16le(_data.data() + 0x06);
    _width      = u16le(_data.data() + 0x08);
    _height     = u16le(_data.data() + 0x0A);
    _delayMs    = u32le(_data.data() + 0x0C);
    _loopOffset = u32le(_data.data() + 0x10);

    // Original player sets 10 fps (100 ms/frame) if delay is 0 or default
    if (_delayMs == 0 || _delayMs > 1000) _delayMs = 100;
    if (_width == 0) _width = 320;
    if (_height == 0) _height = 200;

    _fb.assign(static_cast<size_t>(_width) * _height + 4, 0);
    _pos = 0x80;
    _curFrame = 0;
    _palDirty = false;
    _finished = (_numFrames == 0);
    _open = true;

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
    _open = false;
    _finished = true;
    _data.clear();
    _fb.clear();
    _actFrames.clear();
    _subtitleLines.clear();
    _pos = 0;
    _curFrame = 0;
}

void DfaPlayer::parseAct(const std::vector<uint8_t>& actData) {
    _actFrames.clear();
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
        _actFrames.push_back(std::move(cmds));
    }
}

void DfaPlayer::runActFrame(int frameIdx) {
    if (frameIdx < 0 || static_cast<size_t>(frameIdx) >= _actFrames.size()) return;
    for (const auto& c : _actFrames[frameIdx]) {
        if (c.cmd == -52) { // SFX (RES.009 entry param + 284)
            if (_audio && _res) {
                bool loop = (c.param >= 1000);
                uint16_t idx = static_cast<uint16_t>((c.param % 1000) + 284);
                if (const auto* pcm = _res->get(9, idx)) {
                    if (loop) {
                        _audio->toggleLoopPcm(idx, pcm->data(), pcm->size(), 1.0f);
                    } else {
                        _audio->playPcm(pcm->data(), pcm->size(), false, 1.0f, idx);
                    }
                }
            }
        } else if (c.cmd == -51) { // Music (RES.008)
            if (_audio) {
                if (c.param == -3 || c.param == -4) {
                    _audio->stopMusic();
                } else if (c.param >= 0 && _res) {
                    uint16_t idx = static_cast<uint16_t>(c.param + 34); // GM arrangement
                    const auto* hmp = _res->get(8, idx);
                    if (!hmp) hmp = _res->get(8, static_cast<uint16_t>(c.param));
                    if (hmp) _audio->playHmp(hmp->data(), hmp->size(), true);
                }
            }
        } else if (c.cmd == -50) { // Speech + Subtitle
            if (c.param == -2) {
                _subtitleLines.clear();
            } else if (c.param >= 0) {
                if (_audio && _res) {
                    uint16_t sIdx = static_cast<uint16_t>(c.param + 161);
                    if (const auto* pcm = _res->get(7, sIdx)) {
                        _audio->playSpeech(pcm->data(), pcm->size(), 1.0f);
                    }
                }
                if (_res) {
                    std::string s = _res->getString(static_cast<uint16_t>(c.param + 121));
                    _subtitleLines.clear();
                    size_t start = 0;
                    while (start < s.size() && _subtitleLines.size() < 5) {
                        size_t at = s.find('@', start);
                        if (at == std::string::npos) {
                            _subtitleLines.push_back(s.substr(start));
                            break;
                        }
                        _subtitleLines.push_back(s.substr(start, at - start));
                        start = at + 1;
                    }
                }
            }
        }
    }
}

bool DfaPlayer::stepFrame(Video& video) {
    if (!_open || _finished) return false;
    if (_curFrame >= _numFrames || _pos + 12 > _data.size()) {
        _finished = true;
        return false;
    }

    runActFrame(_curFrame);

    size_t fbSize = static_cast<size_t>(_width) * _height;

    while (_pos + 12 <= _data.size()) {
        uint32_t dataSize  = u32le(_data.data() + _pos + 4);
        uint16_t chunkType = u16le(_data.data() + _pos + 8);
        _pos += 12;

        if (_pos + dataSize > _data.size()) {
            _finished = true;
            return false;
        }
        const uint8_t* src = _data.data() + _pos;
        _pos += dataSize;

        if (chunkType == 0) {
            break; // End of frame
        }

        switch (chunkType) {
            case 1: // 256-color 6-bit VGA palette
                if (dataSize >= 768) {
                    std::memcpy(_pendingPal, src, 768);
                    _palDirty = true;
                }
                break;
            case 2: // Raw frame
                std::memcpy(_fb.data(), src, std::min<size_t>(dataSize, fbSize));
                break;
            case 3:
                decodeChunk3(src, dataSize, _fb.data(), _fb.size());
                break;
            case 4:
                decodeChunk4(src, dataSize, _fb.data(), fbSize, _width);
                break;
            case 5:
                decodeChunk5(src, dataSize, _fb.data(), fbSize, _width);
                break;
            case 6:
                decodeChunk6(src, dataSize, _fb.data(), fbSize);
                break;
            case 7:
                decodeChunk7(src, dataSize, _fb.data(), _fb.size());
                break;
            case 8: // Solid fill
                if (dataSize >= 1) std::memset(_fb.data(), src[0], fbSize);
                break;
            default:
                break;
        }
    }

    if (_palDirty) {
        video.setPalette(_pendingPal, 0, 256);
        _palDirty = false;
    }

    ++_curFrame;
    return true;
}

void DfaPlayer::render(Video& video, const D3GR* subtitleFont) const {
    if (!_open) return;
    int copyW = std::min<int>(_width, Video::SCREEN_W);
    int copyH = std::min<int>(_height, Video::SCREEN_H);
    int offX = (Video::SCREEN_W - copyW) / 2;
    int offY = (Video::SCREEN_H - copyH) / 2;
    uint8_t* dst = video.fb();
    for (int y = 0; y < copyH; ++y) {
        std::memcpy(dst + (offY + y) * Video::SCREEN_W + offX, _fb.data() + y * _width, copyW);
    }

    if (subtitleFont && !_subtitleLines.empty()) {
        int y = 133;
        for (const auto& line : _subtitleLines) {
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
