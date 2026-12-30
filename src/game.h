#pragma once
#include "anvil_dat.h"
#include "audio.h"
#include "d3gr.h"
#include "dfa.h"
#include "level.h"
#include "renderer.h"
#include "res.h"
#include "vfs.h"
#include "video.h"
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

enum class GameMode {
    Intro,
    TitleMenu,
    HeroSelect,
    Dungeon,
    Outside,
    Automap,
    Inventory,
    Dialogue,
    GameOver
};

struct PlayerState {
    int heroIndex = 0; // 0..4
    std::string name = "Hero";
    int levelId = 0;
    int x = 32, y = 32, dir = 0; // 0=N, 1=E, 2=S, 3=W

    int hp = 100, maxHp = 100;
    int sp = 60,  maxSp = 60;
    int strength = 14, agility = 14, stamina = 14, power = 12;
    int weaponXp = 0, magicXp = 0;
    int weaponLevel = 1, magicLevel = 1;
    int selectedSpell = 0; // 0=Heal, 1=Firebolt, 2=Lightning
    bool poisoned = false;

    std::vector<uint16_t> inventory;
    int outsideNode = 1;
    int outsideHeading = 0;
};

class Game {
public:
    bool init(const std::string& dataDir, bool skipIntro = false, int startLevel = -1);
    void run();

    // Headless self-test: verifies VFS, RES, D3GR, DFA, ANVIL.DAT, LEVELS.DAT, and renders test frames
    bool runSelfTest(const std::string& dumpDir = "");

private:
    void handleEvents();
    void update(uint32_t dtMs);
    void render();

    // Intro / Cutscene playback
    void startIntroSequence();
    void playCutscene(const std::vector<std::string>& files, GameMode nextMode);
    void advanceCutscene();

    // Game actions
    void startNewGame(int heroIdx);
    void enterLevel(int levelId, int x = -1, int y = -1, int dir = -1);
    void tryMove(int fwdStep, int rightStep);
    void turn(int delta);
    void interactAhead();
    void meleeAttack();
    void castSpell();
    void updateMonsters(uint32_t nowMs);
    void executeTriggersAt(int x, int y);
    void logMessage(const std::string& msg);
    void playSfx(uint16_t res009Index);
    void playMusic(uint16_t res008Index);

    // Save / Load
    bool saveGame(int slot);
    bool loadGame(int slot);

    // UI Rendering
    void renderTitleMenu();
    void renderHeroSelect();
    void renderHud();
    void renderInventory();
    void renderOutside();
    void renderDialogue();
    void renderCursor();

    Vfs vfs_;
    ResourceManager res_;
    Video video_;
    Audio audio_;
    AnvilDat anvilDat_;
    DungeonLevel level_;
    DungeonRenderer renderer_;
    DfaPlayer dfa_;

    D3GR fontSmall_;
    D3GR fontLarge_;
    D3GR cursorGr_;
    D3GRFrame cursorFrame_;
    D3GRHotspot cursorHotspot_;

    bool running_ = false;
    GameMode mode_ = GameMode::TitleMenu;
    GameMode cutsceneNextMode_ = GameMode::TitleMenu;
    std::vector<std::string> cutsceneQueue_;
    size_t cutsceneIdx_ = 0;
    uint32_t dfaAccumMs_ = 0;

    PlayerState player_;
    int titleSelection_ = 0;
    int heroHover_ = 0;
    int activeEncounter_ = -1;
    std::string dialogueText_;

    // Smooth step transition
    bool stepping_ = false;
    int stepPhase_ = 0;
    uint32_t stepTimerMs_ = 0;
    int stepDestX_ = 0, stepDestY_ = 0;

    // Attack flash feedback
    uint32_t attackFlashMs_ = 0;
    uint32_t hurtFlashMs_ = 0;

    int mouseX_ = 160, mouseY_ = 100;
    std::deque<std::string> log_;
};
