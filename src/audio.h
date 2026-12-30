#pragma once
#include "sys/sys.h"
#include <cstdint>
#include <mutex>
#include <vector>

// Platform-agnostic software audio mixer (driven by sysAudioInit pull callback):
// - 8 simultaneous 11025 Hz 8-bit unsigned mono PCM channels (RES.007 speech + RES.009 SFX)
//   with linear interpolation and anti-aliasing low-pass filter
// - Built-in HMIMIDIP013195 (HMP) MIDI parser + 32-voice stereo polyphonic synthesizer
//   supporting accurate BPM/tempo, CC 7 volume, CC 10 pan, CC 11 expression, pitch bend, and GM timbres
class Audio {
public:
    static constexpr int OUTPUT_RATE = 44100;
    static constexpr int SRC_PCM_RATE = 11025;
    static constexpr int MAX_VOICES = 8;
    static constexpr int MAX_SYNTH_NOTES = 32;

    Audio() = default;
    ~Audio();

    bool init();
    void shutdown();

    void playPcm(const uint8_t* data, size_t len, bool loop = false, float volume = 1.0f, uint32_t tag = 0);
    void playSpeech(const uint8_t* data, size_t len, float volume = 1.0f);
    bool isSpeechPlaying() const;
    void stopSpeech();
    void toggleLoopPcm(uint32_t tag, const uint8_t* data, size_t len, float volume = 1.0f);
    void stopAllPcm();

    void playHmp(const uint8_t* data, size_t len, bool loop = true);
    void stopMusic();

    void setSfxVolume(float v) { sfxVol_ = v; }
    void setMusicVolume(float v) { musicVol_ = v; }
    void setMuted(bool m) { muted_ = m; }
    bool isMuted() const { return muted_; }

private:
    struct PcmVoice {
        bool active = false;
        bool loop = false;
        bool isSpeech = false;
        uint32_t tag = 0;
        float volume = 1.0f;
        double pos = 0.0;
        float lpState = 0.0f; // 1-pole smoothing filter for 11kHz->44kHz
        std::vector<uint8_t> data;
    };

    struct MidiEvent {
        uint32_t tick;
        uint8_t status;
        uint8_t d1;
        uint8_t d2;
        uint32_t tempoUs = 0; // non-zero for Set Tempo meta event (0xFF 0x51)
    };

    struct MidiChannel {
        uint8_t program = 0;
        float volume = 100.0f / 127.0f;
        float expression = 1.0f;
        float pan = 0.5f; // 0=left, 0.5=center, 1=right
        float pitchBend = 1.0f;
    };

    struct SynthNote {
        bool active = false;
        uint8_t channel = 0;
        uint8_t note = 0;
        uint8_t program = 0;
        float phase = 0.0f;
        float basePhaseInc = 0.0f;
        float vel = 0.0f;
        float env = 0.0f;
        float attackRate = 0.01f;
        float decayMul = 0.9999f;
        float releaseMul = 0.9985f;
        bool inAttack = true;
        bool releasing = false;
        bool percussion = false;
        uint32_t rng = 1;
    };

    static void audioCallback(void* userdata, int16_t* stereoS16Out, int frames);
    void mix(int16_t* out, int frames);
    void stepMusic(int frames);
    void handleMidiEvent(const MidiEvent& ev);
    bool parseHmp(const uint8_t* data, size_t len, std::vector<MidiEvent>& outEvents, uint32_t& outDiv, uint32_t& outBpm);

    bool initialized_ = false;
    bool useNativeMidi_ = false;
    mutable std::mutex mtx_;

    PcmVoice voices_[MAX_VOICES];
    SynthNote notes_[MAX_SYNTH_NOTES];
    MidiChannel channels_[16];

    std::vector<MidiEvent> musicEvents_;
    size_t musicIdx_ = 0;
    uint32_t musicDivision_ = 120;
    double musicTick_ = 0.0;
    double ticksPerSample_ = 240.0 / OUTPUT_RATE;
    bool musicPlaying_ = false;
    bool musicLoop_ = true;

    float sfxVol_ = 0.85f;
    float musicVol_ = 0.45f;
    bool muted_ = false;
};
