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
    useNativeMidi_ = sysMidiInit();
    initialized_ = sysAudioInit(OUTPUT_RATE, 1024, &Audio::audioCallback, this);
    return initialized_;
}

void Audio::shutdown() {
    if (initialized_) {
        sysAudioShutdown();
        initialized_ = false;
    }
    if (useNativeMidi_) {
        sysMidiAllNotesOff();
        sysMidiShutdown();
        useNativeMidi_ = false;
    }
}

void Audio::playPcm(const uint8_t* data, size_t len, bool loop, float volume, uint32_t tag) {
    if (!data || len == 0 || !initialized_) return;
    std::lock_guard<std::mutex> lk(mtx_);
    int slot = 0;
    for (int i = 0; i < MAX_VOICES; ++i) {
        if (!voices_[i].active) { slot = i; break; }
    }
    auto& v = voices_[slot];
    v.data.assign(data, data + len);
    v.pos = 0.0;
    v.lpState = 0.0f;
    v.loop = loop;
    v.isSpeech = false;
    v.tag = tag;
    v.volume = std::clamp(volume, 0.0f, 1.5f);
    v.active = true;
}

void Audio::playSpeech(const uint8_t* data, size_t len, float volume) {
    if (!data || len == 0 || !initialized_) return;
    std::lock_guard<std::mutex> lk(mtx_);
    // Replace any currently playing speech voice so lines never talk over each other
    int slot = -1;
    for (int i = 0; i < MAX_VOICES; ++i) {
        if (voices_[i].active && voices_[i].isSpeech) { slot = i; break; }
    }
    if (slot < 0) {
        slot = 0;
        for (int i = 0; i < MAX_VOICES; ++i) {
            if (!voices_[i].active) { slot = i; break; }
        }
    }
    auto& v = voices_[slot];
    v.data.assign(data, data + len);
    v.pos = 0.0;
    v.lpState = 0.0f;
    v.loop = false;
    v.isSpeech = true;
    v.tag = 0;
    v.volume = std::clamp(volume, 0.0f, 1.5f);
    v.active = true;
}

bool Audio::isSpeechPlaying() const {
    if (!initialized_ || muted_) return false;
    std::lock_guard<std::mutex> lk(mtx_);
    for (int i = 0; i < MAX_VOICES; ++i) {
        if (voices_[i].active && voices_[i].isSpeech) return true;
    }
    return false;
}

void Audio::stopSpeech() {
    std::lock_guard<std::mutex> lk(mtx_);
    for (int i = 0; i < MAX_VOICES; ++i) {
        if (voices_[i].active && voices_[i].isSpeech) {
            voices_[i].active = false;
        }
    }
}

void Audio::toggleLoopPcm(uint32_t tag, const uint8_t* data, size_t len, float volume) {
    if (!initialized_) return;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto& v : voices_) {
            if (v.active && v.loop && v.tag == tag) {
                v.active = false; // Already playing -> stop it! (ANVIL.EXE 0x27679)
                return;
            }
        }
    }
    playPcm(data, len, true, volume, tag);
}

void Audio::stopAllPcm() {
    std::lock_guard<std::mutex> lk(mtx_);
    for (auto& v : voices_) v.active = false;
}

bool Audio::parseHmp(const uint8_t* data, size_t len, std::vector<MidiEvent>& outEvents,
                     uint32_t& outDiv, uint32_t& outBpm) {
    outEvents.clear();
    if (!data || len < 0x40) return false;
    if (std::memcmp(data, "HMIMIDIP", 8) != 0) return false;

    uint32_t numTracks = u32le(data + 0x30);
    uint32_t division  = u32le(data + 0x34);
    uint32_t bpm       = u32le(data + 0x38);
    if (numTracks == 0 || numTracks > 64) return false;
    if (division == 0) division = 120;
    if (bpm == 0 || bpm > 300) bpm = 120;
    outDiv = division;
    outBpm = bpm;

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

            if (st == 0xFF) {
                if (p >= end) break;
                uint8_t metaType = *p++;
                uint32_t mlen = 0;
                while (p < end) {
                    uint8_t b = *p++;
                    mlen = (mlen << 7) | (b & 0x7Fu);
                    if (!(b & 0x80u)) break;
                }
                if (p + mlen > end) break;
                if (metaType == 0x51 && mlen == 3) {
                    uint32_t tempoUs = (static_cast<uint32_t>(p[0]) << 16) |
                                       (static_cast<uint32_t>(p[1]) << 8) | p[2];
                    outEvents.push_back(MidiEvent{tick, 0xFF, 0x51, 0, tempoUs});
                }
                p += mlen;
                if (metaType == 0x2F) break;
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
                    outEvents.push_back(MidiEvent{tick, st, d1, 0, 0});
                } else if (hi >= 0x80 && hi <= 0xE0) {
                    if (p + 2 > end) break;
                    uint8_t d1 = *p++;
                    uint8_t d2 = *p++;
                    outEvents.push_back(MidiEvent{tick, st, d1, d2, 0});
                } else {
                    break;
                }
            }
        }
    }

    std::stable_sort(outEvents.begin(), outEvents.end(),
                     [](const MidiEvent& a, const MidiEvent& b) { return a.tick < b.tick; });
    return !outEvents.empty();
}

void Audio::playHmp(const uint8_t* data, size_t len, bool loop) {
    std::vector<MidiEvent> evs;
    uint32_t div = 120, bpm = 120;
    if (!parseHmp(data, len, evs, div, bpm)) return;

    std::lock_guard<std::mutex> lk(mtx_);
    if (useNativeMidi_) sysMidiAllNotesOff();
    musicEvents_ = std::move(evs);
    musicDivision_ = div;
    // HMI SOS HMP delta ticks are pre-scaled to fixed 120 Hz (div ticks/sec)
    ticksPerSample_ = static_cast<double>(div) / static_cast<double>(OUTPUT_RATE);
    musicIdx_ = 0;
    musicTick_ = 0.0;
    musicLoop_ = loop;
    musicPlaying_ = true;
    for (auto& n : notes_) n.active = false;
    for (auto& ch : channels_) ch = MidiChannel{};
}

void Audio::stopMusic() {
    std::lock_guard<std::mutex> lk(mtx_);
    musicPlaying_ = false;
    if (useNativeMidi_) sysMidiAllNotesOff();
    for (auto& n : notes_) n.active = false;
}

void Audio::handleMidiEvent(const MidiEvent& ev) {
    if (ev.status == 0xFF && ev.d1 == 0x51 && ev.tempoUs > 0) {
        double beatsPerSec = 1000000.0 / static_cast<double>(ev.tempoUs);
        ticksPerSample_ = (static_cast<double>(musicDivision_) * beatsPerSec) / OUTPUT_RATE;
        return;
    }

    if (useNativeMidi_) {
        if (!muted_) {
            sysMidiSend(ev.status, ev.d1, ev.d2);
        }
        return;
    }

    uint8_t type = ev.status & 0xF0u;
    uint8_t ch   = ev.status & 0x0Fu;

    if (type == 0xC0) {
        channels_[ch].program = ev.d1;
    } else if (type == 0xB0) {
        if (ev.d1 == 7) channels_[ch].volume = ev.d2 / 127.0f;
        else if (ev.d1 == 11) channels_[ch].expression = ev.d2 / 127.0f;
        else if (ev.d1 == 10) channels_[ch].pan = ev.d2 / 127.0f;
        else if (ev.d1 == 120 || ev.d1 == 123) {
            for (auto& n : notes_) {
                if (n.active && n.channel == ch) n.releasing = true;
            }
        }
    } else if (type == 0xE0) {
        int val = (static_cast<int>(ev.d2) << 7) | ev.d1;
        float semi = ((val - 8192) / 8192.0f) * 2.0f;
        channels_[ch].pitchBend = std::pow(2.0f, semi / 12.0f);
    } else if (type == 0x90 && ev.d2 > 0) {
        int slot = 0;
        float lowestEnv = 999.0f;
        for (int i = 0; i < MAX_SYNTH_NOTES; ++i) {
            if (!notes_[i].active) { slot = i; break; }
            if (notes_[i].releasing && notes_[i].env < lowestEnv) {
                lowestEnv = notes_[i].env;
                slot = i;
            }
        }
        auto& n = notes_[slot];
        n.active = true;
        n.channel = ch;
        n.note = ev.d1;
        n.program = channels_[ch].program;
        n.percussion = (ch == 9);
        double freq = 440.0 * std::pow(2.0, (static_cast<int>(ev.d1) - 69) / 12.0);
        n.phase = 0.0f;
        n.basePhaseInc = static_cast<float>(freq * 6.28318530718 / OUTPUT_RATE);
        n.vel = (ev.d2 / 127.0f) * 0.14f;
        n.env = 0.0f;
        n.inAttack = true;
        n.releasing = n.percussion;
        n.rng = 0x12345678u ^ (ev.d1 * 2654435761u);

        // GM instrument family ADSR shaping
        int fam = n.program / 8;
        if (n.percussion) {
            n.attackRate = 0.25f; n.decayMul = 0.9965f; n.releaseMul = 0.9965f;
        } else if (fam == 5 || fam == 6 || fam == 11) { // Strings / Choir / Pad: slow warm attack
            n.attackRate = 0.0008f; n.decayMul = 0.99998f; n.releaseMul = 0.9992f;
        } else if (fam == 7 || fam == 8) { // Brass / Reed
            n.attackRate = 0.003f; n.decayMul = 0.99995f; n.releaseMul = 0.9988f;
        } else if (fam == 4) { // Bass
            n.attackRate = 0.015f; n.decayMul = 0.99985f; n.releaseMul = 0.9985f;
        } else { // Piano / Harp / Pluck / Organ
            n.attackRate = 0.02f; n.decayMul = 0.99982f; n.releaseMul = 0.9985f;
        }
    } else if (type == 0x80 || (type == 0x90 && ev.d2 == 0)) {
        for (auto& n : notes_) {
            if (n.active && n.channel == ch && n.note == ev.d1) {
                n.releasing = true;
            }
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

    constexpr int BLOCK = 64;
    const double pcmStep = static_cast<double>(SRC_PCM_RATE) / static_cast<double>(OUTPUT_RATE);

    for (int offset = 0; offset < frames; offset += BLOCK) {
        int count = std::min(BLOCK, frames - offset);
        stepMusic(count);

        for (int i = 0; i < count; ++i) {
            float sampleL = 0.0f;
            float sampleR = 0.0f;

            // Mix PCM voices (RES.007 / RES.009) with linear interpolation + gentle low-pass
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
                size_t idx2 = (idx + 1 < v.data.size()) ? (idx + 1) : (v.loop ? 0 : idx);
                float frac = static_cast<float>(v.pos - static_cast<double>(idx));
                float s0 = (static_cast<float>(v.data[idx]) - 128.0f) / 128.0f;
                float s1 = (static_cast<float>(v.data[idx2]) - 128.0f) / 128.0f;
                float raw = s0 + frac * (s1 - s0);
                // Smooth 1-pole low-pass to remove 11kHz Nyquist aliasing
                v.lpState += 0.45f * (raw - v.lpState);
                float s = v.lpState * v.volume * sfxVol_;
                sampleL += s;
                sampleR += s;
                v.pos += pcmStep;
            }

            // Mix 32-voice stereo polyphonic HMP software synth (when native hardware MIDI is not active)
            if (musicPlaying_ && !useNativeMidi_) {
                float msL = 0.0f, msR = 0.0f;
                for (auto& n : notes_) {
                    if (!n.active) continue;
                    const auto& ch = channels_[n.channel];

                    // Envelope update
                    if (n.inAttack) {
                        n.env += n.attackRate;
                        if (n.env >= 1.0f) { n.env = 1.0f; n.inAttack = false; }
                    } else if (n.releasing) {
                        n.env *= n.releaseMul;
                    } else {
                        n.env *= n.decayMul;
                    }
                    if (!n.inAttack && n.env < 0.0015f) {
                        n.active = false;
                        continue;
                    }

                    float osc = 0.0f;
                    if (n.percussion) {
                        n.rng = n.rng * 1664525u + 1013904223u;
                        float noise = static_cast<int32_t>(n.rng) / 2147483648.0f;
                        // Kick drum (35,36) gets low sine thump; snare/hihat get filtered noise
                        if (n.note == 35 || n.note == 36) {
                            osc = std::sin(n.phase) * 0.8f + noise * 0.15f;
                            n.phase += 0.015f;
                        } else {
                            osc = noise * 0.42f;
                        }
                    } else {
                        float inc = n.basePhaseInc * ch.pitchBend;
                        int fam = n.program / 8;
                        if (fam == 5 || fam == 6 || fam == 11) {
                            // Strings/Choir: mellow saw-like additive harmonics
                            osc = 0.65f * std::sin(n.phase) + 0.25f * std::sin(n.phase * 2.0f) + 0.10f * std::sin(n.phase * 3.0f);
                        } else if (fam == 7 || fam == 8) {
                            // Brass: bright FM
                            osc = std::sin(n.phase + 0.65f * n.env * std::sin(n.phase));
                        } else if (fam == 4) {
                            // Bass: deep fundamental + 2nd harmonic
                            osc = 0.78f * std::sin(n.phase) + 0.22f * std::sin(n.phase * 2.0f);
                        } else {
                            // Piano/Organ/Harp: clean FM bell-warmth
                            osc = std::sin(n.phase + 0.30f * n.env * std::sin(n.phase * 2.0f));
                        }
                        n.phase += inc;
                        if (n.phase > 6.2831853f) n.phase -= 6.2831853f;
                    }

                    float gain = n.vel * n.env * ch.volume * ch.expression;
                    msL += osc * gain * (1.0f - ch.pan * 0.5f);
                    msR += osc * gain * (0.5f + ch.pan * 0.5f);
                }
                sampleL += msL * musicVol_;
                sampleR += msR * musicVol_;
            }

            // Soft-clipping (tanh) prevents harsh digital distortion
            sampleL = std::tanh(sampleL);
            sampleR = std::tanh(sampleR);
            out[(offset + i) * 2 + 0] = static_cast<int16_t>(sampleL * 32000.0f);
            out[(offset + i) * 2 + 1] = static_cast<int16_t>(sampleR * 32000.0f);
        }
    }
}

void Audio::audioCallback(void* userdata, int16_t* stereoS16Out, int frames) {
    auto* self = static_cast<Audio*>(userdata);
    self->mix(stereoS16Out, frames);
}
