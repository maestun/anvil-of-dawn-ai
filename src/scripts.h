#pragma once
#include "anvil_dat.h"
#include "level.h"
#include "res.h"
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// Callbacks from the Level Trigger VM and Encounter Dialogue VM back into Game state
struct ScriptHost {
    std::function<void(const std::string&)> log;
    std::function<void(uint16_t)> playSfx;
    std::function<void(uint16_t)> playSpeech;
    std::function<void(const std::string&)> playDfa;
    std::function<void(int)> addJournal;
    std::function<void(int)> learnSpell;
    std::function<void(int, int, int, int)> castTrapSpell; // spellId, x, y, dir
    std::function<bool(uint16_t, bool)> hasOrTakeItem;     // itemId, remove
    std::function<void(uint16_t)> giveItem;                // itemId
    std::function<void()> healFull;
    std::function<void(int)> damagePlayer;
    std::function<void(int, int, int, int)> teleportPlayer; // level, x, y, dir
    std::function<void(const std::string&, bool, int)> showDialogueLine; // text, isPlayer, voiceResIdx (-1 if none)
    std::function<void(uint32_t)> waitDialogueMs;
    std::function<void(uint8_t)> setNpcFrame;
    std::function<void(int)> despawnCurrentNpc;
    std::function<void()> killPlayer;
    std::function<void()> onEndEncounter;

    int* playerX = nullptr;
    int* playerY = nullptr;
    int* playerDir = nullptr;
    int* playerHp = nullptr;
    int* playerMaxHp = nullptr;
    int* playerSp = nullptr;
    int* heroIdx = nullptr;
};

// Level Trigger Bytecode VM (ANVIL.EXE 0x12ea4, opcodes 1..13)
class LevelTriggerVM {
public:
    void init(DungeonLevel* level, ResourceManager* res, AnvilDat* anvilDat, ScriptHost* host);

    void execTrigger(int triggerId);
    void activateCell(int x, int y);
    void deactivateCell(int x, int y);
    void toggleCell(int x, int y);
    void rebindTrigger(int x, int y, uint8_t param1, int16_t value);

    // Check pressure plates & floor hazards when player enters or leaves a cell
    void onCellEntered(int x, int y);
    void onCellLeft(int x, int y);
    void checkPressurePlatePress(Thing& plate);
    void checkPressurePlateRelease(Thing& plate);

    // Opcode 13: hero monologue + voice (0x37788)
    void playHeroMonologue(int monologueId);

private:
    bool isDoorCellClear(int x, int y) const;
    void checkPlayerCellEffects(int x, int y);

    DungeonLevel* level_ = nullptr;
    ResourceManager* res_ = nullptr;
    AnvilDat* anvilDat_ = nullptr;
    ScriptHost* host_ = nullptr;
    bool spokenFlags_[33] = {};
};

// Encounter / Dialogue Bytecode VM (ANVIL.EXE 0x35b00..0x37b62, opcodes 0x00..0x17)
class EncounterVM {
public:
    void init(AnvilDat* anvilDat, ResourceManager* res, LevelTriggerVM* triggerVm, ScriptHost* host);

    bool startEncounter(int encounterId);
    bool selectTopic(int visibleRow);
    void endEncounter();

    bool isActive() const { return active_; }
    int encounterId() const { return encId_; }

    struct VisibleTopic {
        int slot;       // 0..15 in EncounterRecord::topics
        uint8_t topicId;
        uint8_t flags;  // bit 1 = highlighted, bit 2 = asked
        std::string label;
    };
    std::vector<VisibleTopic> visibleTopics() const;

private:
    void runScript(uint32_t scriptResId, bool isExitPass);
    void showDialogue(uint32_t baseTextResId, int offset);
    int32_t resolveVal(int16_t v) const;

    AnvilDat* anvilDat_ = nullptr;
    ResourceManager* res_ = nullptr;
    LevelTriggerVM* triggerVm_ = nullptr;
    ScriptHost* host_ = nullptr;

    bool active_ = false;
    int encId_ = -1;
    uint32_t baseTextResId0_ = 0;
    EncounterRecord curEnc_{};
};

// Monster / Effect Animation Script Parser (RES.000[2..121], exact ANVIL.EXE 0x1d943..0x1da0b)
// Monster states: 0=Attack, 1=Death, 2=Hurt, 3=Idle, 4=Walk, 5=Ranged/Special
struct AnimScript {
    struct Step {
        uint8_t frame = 0;
        bool flipH = false;
        bool hitTrigger = false; // Exact ANVIL.EXE 0x9E melee hit opcode on this frame
        int8_t sfxSlot = -2;     // Exact ANVIL.EXE 0xA5 (-1 ambient) / 0xA6..0xAB (0..5 monster SFX), -2 = none
    };
    std::vector<std::vector<Step>> states; // Up to 6 (monster) or 10 (effect) states delimited by 0x9D
    // Exact ANVIL.EXE 0x7eef0 (0xd3 bytes) NPC bytecode & state offsets (10 states, opcodes 0x9E <nextState>, 0xAB <sfx>, >=100 HFlip)
    std::vector<int8_t> rawBytecode;
    uint16_t stateOffsets[10] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    int numRawStates = 0;
    bool load(ResourceManager& res, uint16_t res000Index);
    uint8_t sampleFrame(int stateIdx, int tick, bool* outFlipH = nullptr, bool* outHit = nullptr, int8_t* outSfxSlot = nullptr) const;
};
