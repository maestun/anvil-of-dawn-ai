#include "audio.h"
#include <algorithm>
#include <cmath>
#include <cstring>

static uint32_t u32le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

Audio::~Audio() {
    shutdown();
}

bool Audio::init() {
    SDL_AudioSpec want{}, have{};
    want.freq = OUTPUT_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = &Audio::sdlCallback;
    want.userdata = this;

    dev_ = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (dev_ == 0) return false;
    SDL_PauseAudioDevice(dev_, 0);
    return true;
}

void Audio::shutdown() {
    if (dev_ != 0) {
        SDL_CloseAudioDevice(dev_);
        dev_ = 0;
    }
}

void Audio::playPcm(const uint8_t* data, size_t len, bool loop, float volume) {
    if (!data || len == 0 || dev_ == 0) return;
    std::lock_guard<std::mutex> lk(mtx_);
    int slot = 0;
    for (int i = 0; i < MAX_VOICES; ++i) {
        if (!voices_[i].active) { slot = i; break; }
    }
    auto& v = voices_[slot];
    v.data.assign(data, data + len);
    v.pos = 0.0;
    v.loop = loop;
    v.volume = std::clamp(volume, 0.0f, 1.5f);
    v.active = true;
}

void Audio::stopAllPcm() {
    std::lock_guard<std::mutex> lk(mtx_);
    for (auto& v : voices_) v.active = false;
}

bool Audio::parseHmp(const uint8_t* data, size_t len, std::vector<MidiEvent>& outEvents) {
    outEvents.clear();
    if (!data || len < 0x38) return false;
    if (std::memcmp(data, "HMIMIDIP", 8) != 0) return false;

    uint32_t branchOff = u32le(data + 0x20);
    uint32_t numTracks = u32le(data + 0x30);
    uint32_t division  = u32le(data + 0x34);
    if (numTracks == 0 || numTracks > 64) return false;
    if (division == 0) division = 120;
    ticksPerSample_ = static_cast<double>(division) / static_cast<double>(OUTPUT_RATE);

    // HMIMIDIP013195 tracks start at 0x308 (standard HMP v2 header = 0x308 or 0x388)
    // Locate first track chunk cleanly: each track has 12-byte header (trackNum, trackLen, channel)
    size_t pos = (std::memcmp(data + 8, "013195", 6) == 0) ? 0x388 : 0x308;
    if (pos >= len) return false;

    for (uint32_t t = 0; t < numTracks && pos + 12 <= len; ++t) {
        uint32_t trkLen = u32le(data + pos + 4);
        if (trkLen < 12 || pos + trkLen > len) break;
        const uint8_t* p = data + pos + 12;
        const uint8_t* end = data + pos + trkLen;
        pos += trkLen;

        uint32_t tick = 0;
        uint8_t runningStatus = 0;

        while (p < end) {
            // HMP variable-length delta: little-endian 7-bit, MSB=1 terminates!
            uint32_t delta = 0;
            int shift = 0;
            while (p < end) {
                uint8_t b = *p++;
                delta |= static_cast<uint32_t>(b & 0x7Fu) << shift;
                shift += 7;
                if (b & 0x80u) break;
                if (shift > 28) break;
            }
            tick += delta;
            if (p >= end) break;

            uint8_t st = *p;
            if (st & 0x80u) {
                ++p;
                runningStatus = st;
            } else {
                st = runningStatus;
            }

            if (st == 0xFF) { // Meta event
                if (p >= end) break;
                uint8_t metaType = *p++;
                uint32_t mlen = 0;
                while (p < end) {
                    uint8_t b = *p++;
                    mlen = (mlen << 7) | (b & 0x7Fu);
                    if (!(b & 0x80u)) break;
                }
                if (p + mlen > end) break;
                p += mlen;
                if (metaType == 0x2F) break; // End of track
            } else if (st == 0xF0 || st == 0xF7) {
                uint32_t slen = 0;
                while (p < end) {
                    uint8_t b = *p++;
                    slen = (slen << 7) | (b & 0x7Fu);
                    if (!(b & 0x80u)) break;
                }
                if (p + slen > end) break;
                p += slen;
            } else {
                uint8_t hi = st & 0xF0u;
                if (hi == 0xC0 || hi == 0xD0) {
                    if (p + 1 > end) break;
                    uint8_t d1 = *p++;
                    outEvents.push_back(MidiEvent{tick, st, d1, 0});
                } else if (hi >= 0x80 && hi <= 0xE0) {
                    if (p + 2 > end) break;
                    uint8_t d1 = *p++;
                    uint8_t d2 = *p++;
                    outEvents.push_back(MidiEvent{tick, st, d1, d2});
                } else {
                    break;
                }
            }
        }
    }

    (void)branchOff;
    std::stable_sort(outEvents.begin(), outEvents.end(),
                     [](const MidiEvent& a, const MidiEvent& b) { return a.tick < b.tick; });
    return !outEvents.empty();
}

void Audio::playHmp(const uint8_t* data, size_t len, bool loop) {
    std::vector<MidiEvent> evs;
    if (!parseHmp(data, len, evs)) return;

    std::lock_guard<std::mutex> lk(mtx_);
    musicEvents_ = std::move(evs);
    musicIdx_ = 0;
    musicTick_ = 0.0;
    musicLoop_ = loop;
    musicPlaying_ = true;
    for (auto& n : notes_) n.active = false;
}

void Audio::stopMusic() {
    std::lock_guard<std::mutex> lk(mtx_);
    musicPlaying_ = false;
    for (auto& n : notes_) n.active = false;
}

void Audio::handleMidiEvent(const MidiEvent& ev) {
    uint8_t type = ev.status & 0xF0u;
    uint8_t ch   = ev.status & 0x0Fu;

    if (type == 0x90 && ev.d2 > 0) { // Note On
        int slot = 0;
        for (int i = 0; i < MAX_SYNTH_NOTES; ++i) {
            if (!notes_[i].active) { slot = i; break; }
            if (notes_[i].releasing) slot = i;
        }
        auto& n = notes_[slot];
        n.active = true;
        n.channel = ch;
        n.note = ev.d1;
        n.percussion = (ch == 9);
        double freq = 440.0 * std::pow(2.0, (static_cast<int>(ev.d1) - 69) / 12.0);
        n.phase = 0.0f;
        n.phaseInc = static_cast<float>(freq * 6.28318530718 / OUTPUT_RATE);
        n.amp = (ev.d2 / 127.0f) * 0.14f;
        n.env = 1.0f;
        n.releasing = n.percussion;
        n.rng = 0x12345678u ^ (ev.d1 * 2654435761u);
    } else if (type == 0x80 || (type == 0x90 && ev.d2 == 0)) { // Note Off
        for (auto& n : notes_) {
            if (n.active && n.channel == ch && n.note == ev.d1) {
                n.releasing = true;
            }
        }
    } else if (type == 0xB0 && (ev.d1 == 120 || ev.d1 == 123)) { // All sound/notes off
        for (auto& n : notes_) {
            if (n.active && n.channel == ch) n.releasing = true;
        }
    }
}

void Audio::stepMusic(int frames) {
    if (!musicPlaying_ || musicEvents_.empty()) return;
    musicTick_ += ticksPerSample_ * frames;
    while (musicIdx_ < musicEvents_.size() && musicEvents_[musicIdx_].tick <= musicTick_) {
        handleMidiEvent(musicEvents_[musicIdx_]);
        ++musicIdx_;
    }
    if (musicIdx_ >= musicEvents_.size()) {
        if (musicLoop_) {
            musicIdx_ = 0;
            musicTick_ = 0.0;
        } else {
            musicPlaying_ = false;
        }
    }
}

void Audio::mix(int16_t* out, int frames) {
    std::memset(out, 0, static_cast<size_t>(frames) * 2 * sizeof(int16_t));
    if (muted_) return;

    std::lock_guard<std::mutex> lk(mtx_);

    // Step MIDI sequencer in 64-sample blocks for crisp timing
    constexpr int BLOCK = 64;
    const double pcmStep = static_cast<double>(SRC_PCM_RATE) / static_cast<double>(OUTPUT_RATE);

    for (int offset = 0; offset < frames; offset += BLOCK) {
        int count = std::min(BLOCK, frames - offset);
        stepMusic(count);

        for (int i = 0; i < count; ++i) {
            float sample = 0.0f;

            // Mix PCM voices (RES.007 / RES.009)
            for (auto& v : voices_) {
                if (!v.active || v.data.empty()) continue;
                size_t idx = static_cast<size_t>(v.pos);
                if (idx >= v.data.size()) {
                    if (v.loop) {
                        v.pos = 0.0;
                        idx = 0;
                    } else {
                        v.active = false;
                        continue;
                    }
                }
                float s = (static_cast<float>(v.data[idx]) - 128.0f) / 128.0f;
                sample += s * v.volume * sfxVol_;
                v.pos += pcmStep;
            }

            // Mix polyphonic HMP synth (warm FM-like fundamental + 2nd harmonic)
            if (musicPlaying_) {
                float ms = 0.0f;
                for (auto& n : notes_) {
                    if (!n.active) continue;
                    float osc = 0.0f;
                    if (n.percussion) {
                        n.rng = n.rng * 1664525u + 1013904223u;
                        osc = (static_cast<int32_t>(n.rng) / 2147483648.0f) * 0.5f;
                        n.env *= 0.9985f;
                    } else {
                        float mod = 0.35f * std::sin(n.phase * 2.0f);
                        osc = std::sin(n.phase + mod);
                        n.phase += n.phaseInc;
                        if (n.phase > 6.2831853f) n.phase -= 6.2831853f;
                        if (n.releasing) n.env *= 0.9990f;
                        else n.env *= 0.99993f;
                    }
                    ms += osc * n.amp * n.env;
                    if (n.env < 0.002f) n.active = false;
                }
                sample += ms * musicVol_;
            }

            sample = std::clamp(sample, -1.0f, 1.0f);
            int16_t s16 = static_cast<int16_t>(sample * 32767.0f);
            out[(offset + i) * 2 + 0] = s16;
            out[(offset + i) * 2 + 1] = s16;
        }
    }
}

void Audio::sdlCallback(void* userdata, Uint8* stream, int len) {
    auto* self = static_cast<Audio*>(userdata);
    int frames = len / (2 * static_cast<int>(sizeof(int16_t)));
    self->mix(reinterpret_cast<int16_t*>(stream), frames);
}
