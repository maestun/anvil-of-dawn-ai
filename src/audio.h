#pragma once
#include <SDL.h>
#include <cstdint>
#include <mutex>
#include <vector>

// Native SDL2 audio mixer:
// - 8 simultaneous 11025 Hz 8-bit unsigned mono PCM channels (RES.007 speech + RES.009 SFX)
// - Built-in HMIMIDIP013195 (HMP) MIDI parser + polyphonic synthesizer for RES.008 music
class Audio {
public:
    static constexpr int OUTPUT_RATE = 44100;
    static constexpr int SRC_PCM_RATE = 11025;
    static constexpr int MAX_VOICES = 8;
    static constexpr int MAX_SYNTH_NOTES = 24;

    Audio() = default;
    ~Audio();

    bool init();
    void shutdown();

    // Play raw 11025 Hz 8-bit unsigned mono PCM (copies bytes into voice buffer)
    void playPcm(const uint8_t* data, size_t len, bool loop = false, float volume = 1.0f);
    void stopAllPcm();

    // Play HMIMIDIP013195 (HMP) music from RES.008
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
        float volume = 1.0f;
        double pos = 0.0;
        std::vector<uint8_t> data;
    };

    struct MidiEvent {
        uint32_t tick;
        uint8_t status;
        uint8_t d1;
        uint8_t d2;
    };

    struct SynthNote {
        bool active = false;
        uint8_t channel = 0;
        uint8_t note = 0;
        float phase = 0.0f;
        float phaseInc = 0.0f;
        float amp = 0.0f;
        float env = 0.0f;
        bool releasing = false;
        bool percussion = false;
        uint32_t rng = 1;
    };

    static void sdlCallback(void* userdata, Uint8* stream, int len);
    void mix(int16_t* out, int frames);
    void stepMusic(int frames);
    void handleMidiEvent(const MidiEvent& ev);
    bool parseHmp(const uint8_t* data, size_t len, std::vector<MidiEvent>& outEvents);

    SDL_AudioDeviceID dev_ = 0;
    std::mutex mtx_;

    PcmVoice voices_[MAX_VOICES];
    SynthNote notes_[MAX_SYNTH_NOTES];

    std::vector<MidiEvent> musicEvents_;
    size_t musicIdx_ = 0;
    double musicTick_ = 0.0;
    double ticksPerSample_ = 120.0 / OUTPUT_RATE;
    bool musicPlaying_ = false;
    bool musicLoop_ = true;

    float sfxVol_ = 0.85f;
    float musicVol_ = 0.40f;
    bool muted_ = false;
};
