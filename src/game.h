#pragma once
#include "anvil_dat.h"
#include "audio.h"
#include "d3gr.h"
#include "dfa.h"
#include "level.h"
#include "loc.h"
#include "renderer.h"
#include "res.h"
#include "scripts.h"
#include "vfs.h"
#include "video.h"
#include <array>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

enum class GameMode {
    Intro,
    TitleMenu,
    HeroSelect,
    Dungeon,
    Outside,
    Automap,
    Inventory,
    Journal,
    Spellbook,
    Options,
    SaveLoad,
    LevelUp,
    Dialogue,
    ScrollReader,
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
    int skillPoints = 0;
    std::array<uint8_t, 4> weaponSkills = {1, 1, 1, 1};           // 4 weapon skills (max 10)
    std::array<uint8_t, 7> magicSchools = {1, 1, 1, 1, 1, 1, 1};  // 7 magic schools (max 10)
    std::array<bool, 24> knownSpells{};                           // 24 learnable spellbook spells
    int selectedSpellBookIdx = -1; // -1 = empty spell hand until selected in Spellbook
    bool poisoned = false;

    int16_t equippedWeapon = -1;   // -1 = empty hand (0x08..0x1b, 0xc2)
    int16_t equippedArmor = -1;    // 0x00..0x07
    int16_t equippedAmulet = -1;   // 0x97..0xA1 (passive stat/protection/regen amulets)
    std::vector<uint16_t> inventory;
    std::unordered_map<uint16_t, std::vector<uint16_t>> containerContents; // Pouches/Chests (0x73..0x78)
    std::vector<int> journal;      // Quest journal IDs (RES.000[0x02A7 + id])
    std::unordered_map<uint32_t, std::string> mapNotes; // Automap cell text annotations ((lvl<<12)|(y<<6)|x)

    // Active utility spell & potion buff timers (ms remaining; ANVIL.EXE 0x232e0..0x23510)
    uint32_t graniteWardMs = 0;    // Spell 1: +6 AC / physical resistance
    uint32_t fireHavenMs = 0;      // Spell 11: fire/magic damage reduction
    uint32_t reflectionsMs = 0;    // Spell 13: magic reflection / reduction
    uint32_t strengthBuffMs = 0;   // Spell 23 / Strength potion: +4 Str
    uint32_t staminaBuffMs = 0;    // Stamina potion: +4 Sta
    uint32_t agilityBuffMs = 0;    // Agility potion: +4 Agi
    uint32_t rageBuffMs = 0;       // Spell 24: +50% melee damage
    uint32_t shadowCloakMs = 0;    // Spell 26: stealth / invisibility
    uint32_t soulLinkMs = 0;       // Spell 27: prevents lethal hit once

    int outsideNode = 1;
    int outsideHeading = 0;
};

class Game {
public:
    bool init(const std::string& dataDir, bool skipIntro = false, int startLevel = -1, const std::string& lang = "");
    void run();

    // Headless self-test: verifies VFS, RES, D3GR, DFA, ANVIL.DAT, LEVELS.DAT, TriggerVM, EncounterVM, TurnRenderer
    bool runSelfTest(const std::string& dumpDir = "");

private:
    void setupScriptHost();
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
    void useStairs(const Thing& t);
    bool useDungeonExit(const Thing& t);
    bool useWarpPortal(const Thing& t);
    void turn(int delta);
    void interactAhead();
    void meleeAttack();
    void resolveMeleeHit();
    void damageMonster(int monsterIdx, int dmg, const std::string& hitMsgPrefix);
    void dropMonsterLoot(MonsterInstance& m, int x, int y);
    void castSpell();
    void castSpellById(int spellId, int originX, int originY, int dir, bool isTrap);
    void useInventoryItem(size_t invIdx);
    bool useItemById(uint16_t itemId);
    void returnHeldItemToBag();
    void dropItemToFloor(uint16_t itemId);
    void cycleSpellbook(int delta);
    int totalCarryWeight() const;
    int effectiveStrength() const;
    int effectiveStamina() const;
    int effectiveAgility() const;
    int effectivePower() const;
    int effectiveAC() const;
    int exertionPenalty() const;
    bool hasItemAnywhere(uint16_t itemId) const;
    void openScrollReader(uint16_t itemId, GameMode returnMode);
    void openPlaqueReader(uint16_t textResIdx, GameMode returnMode);
    std::string itemName(uint16_t itemId);
    std::string spellName(int bookIdx);
    static int rollDice(const char* diceStr);
    void addJournalEntry(int id);
    void initLevelNpcs();
    void updateNpcs(uint32_t nowMs);
    void updateMonsters(uint32_t nowMs);
    void travelOutside();
    void logMessage(const std::string& msg);
    void playSfx(uint16_t res009Index);
    void playSfxAt(uint16_t res009Index, int srcX, int srcY);
    void playSpeech(uint16_t res007Index);
    void playMusic(uint16_t res008Index);

    // Save / Load
    bool saveGame(int slot);
    bool loadGame(int slot);
    void loadOptions();
    void saveOptions();

    // Mouse & cursor helpers
    int computeDungeonCursor() const;
    int computeOutsideCursor() const;
    bool outsideCanMoveForward() const;
    bool hasAheadOfType(uint8_t thingType, int maxDist = 1) const;
    void updateDoorAnimations(uint32_t dtMs);
    void updateProjectiles(uint32_t dtMs);
    bool checkStairsAt(int x, int y);
    static int heroAtX(int x);

    // UI Rendering
    void readHeroPresetStats(int heroIdx, int& str, int& sta, int& agi, int& pwr, int mode = 0);
    void renderMiniViewport(int dstX, int dstY, int dstW, int dstH);
    void renderTitleMenu();
    void renderHeroSelect();
    void renderHud();
    void renderInventory();
    void renderJournal();
    void renderSpellbook();
    void renderOptions();
    void applyOptionsAudio();
    void renderSaveLoad();
    std::string saveSlotLabel(int slot);
    void renderLevelUp();
    void renderOutside();
    void renderDialogue();
    void renderScrollReader();
    void advanceDialogueQueue();
    void drawDialogueSubtitle(const D3GR& font, const std::string& text, int baseY);
    void renderCursor();

    Vfs vfs_;
    ResourceManager res_;
    Video video_;
    Audio audio_;
    AnvilDat anvilDat_;
    DungeonLevel level_;
    std::unordered_map<int, DungeonLevel> levelCache_; // Persists visited floor states across stairs & overworld
    DungeonRenderer renderer_;
    DfaPlayer dfa_;
    Loc loc_;

    ScriptHost scriptHost_;
    LevelTriggerVM triggerVm_;
    EncounterVM encounterVm_;
    std::unordered_map<uint16_t, AnimScript> animScripts_;

    D3GR fontSmall_;    // RES.001[2]  (4x6 white shadowed — UI labels, automap legend)
    D3GR fontLarge_;    // RES.001[0]  (12x10 gold Gothic — dialogue active, titles)
    D3GR fontBlue_;     // RES.001[1]  (12x10 blue Gothic — dialogue visited)
    D3GR fontJournal_;   // RES.001[5]  (7x7 sepia handwritten — quest journal)
    D3GR fontSpellbook_; // RES.001[224] (Spellbook tome script, ANVIL.EXE 0x31ebf)
    D3GR fontOrange_;   // RES.001[6]  (5x7 orange shadowed — automap title)
    D3GR fontGold_;     // RES.001[32] (12x10 cream/gold Gothic — hero name, detail headers)
    D3GR fontWhite_;    // RES.001[33] (12x10 white Gothic — detail stat labels)
    D3GR fontSaveNormal_; // RES.001[199] (Save/Load unselected slot font, ANVIL.EXE 0x3aa6e)
    D3GR fontSaveSel_;    // RES.001[200] (Save/Load selected slot font, ANVIL.EXE 0x3aa67)
    D3GR fontScroll_;     // RES.001[5]   (Scroll Reader handwritten font, ANVIL.EXE 0x3283f)
    D3GR fontPlaque_;     // RES.001[227] (Plaque Reader font, ANVIL.EXE 0x32ad7)
    D3GR fontSubtitle_;   // RES.001[226] (DFA subtitles)
    D3GR cursorGr_;
    D3GRFrame cursorFrame_;
    D3GRHotspot cursorHotspot_;

    bool running_ = false;
    GameMode mode_ = GameMode::TitleMenu;
    GameMode cutsceneNextMode_ = GameMode::TitleMenu;
    std::vector<std::string> cutsceneQueue_;
    size_t cutsceneIdx_ = 0;
    uint32_t dfaStartTick_ = 0;

    PlayerState player_;
    int titleSelection_ = 0;
    int heroHover_ = 2;
    int heroSelected_ = -1;
    bool heroDetailOpen_ = false;
    bool heroCustomizeMode_ = false;
    std::string heroCustomName_;
    std::array<int, 4> heroCustomStats_ = {8, 7, 4, 1};
    std::array<int, 4> heroBaseStats_ = {5, 4, 2, 1};
    int heroBonusPoints_ = 0;
    bool heroAnimActive_ = false;
    int heroAnimFrame_ = 0;
    uint32_t heroAnimTimerMs_ = 0;
    int levelUpCursor_ = 0;
    int invTab_ = 0; // 0=Attributes, 1=Weapons, 2=Armor, 3=Active Magics, 4=Afflictions, 5=Weight
    int16_t heldItem_ = -1; // Cursor-held inventory item (ANVIL.EXE RES.001[204] click-to-hold behaviour)
    int16_t openContainerId_ = -1; // Open pouch/chest itemId (0x73..0x78) in right-hand container pane
    std::string invInfoText_; // Examine / HP-SP info displayed in Inventory parchment bar
    // Scroll / Plaque Reader state (ANVIL.EXE 0x325b8..0x32ad0)
    std::string scrollReaderText_;
    int scrollReaderIllustFrame_ = -1; // 0..13 for RES.001[223] spell scroll illustration, -1 = none
    bool scrollReaderIsPlaque_ = false;
    GameMode scrollReaderReturnMode_ = GameMode::Inventory;
    int journalPage_ = 0; // Current page in Quest Journal (ANVIL.EXE byte [0x78439])
    // Authentic ANVIL.EXE 0x812ec..0x812f2 Options state (RES.001[201] / RES.001[219])
    uint32_t optFlags_ = 0x08 | 0x10 | 0x20 | 0x40 | 0x80; // Hands, Spells, Automap, Voices, Subtitles ON
    int optVolume_ = 64;     // 0..80 (ANVIL.EXE 0x812f0)
    int optBalance_ = 0;     // -40..+40 (ANVIL.EXE 0x812f1)
    int optBrightness_ = 0;  // -40..+40 (ANVIL.EXE 0x812f2)
    int optDragSlider_ = 0;  // 0=none, 1=volume, 2=balance, 3=brightness
    int saveSelected_ = 0;   // 0..9 Save/Load highlighted slot (ANVIL.EXE [0x82a85])
    int saveScroll_ = 0;     // 0..5 Save/Load scroll offset (ANVIL.EXE [0x82a83])
    bool saveLoadFromTitle_ = false;
    // Automap drag-panning state (ANVIL.EXE RES.001[208])
    int automapPanX_ = 0;
    int automapPanY_ = 0;
    bool automapDragging_ = false;
    int automapDragStartX_ = 0;
    int automapDragStartY_ = 0;
    int automapDragOrigPanX_ = 0;
    int automapDragOrigPanY_ = 0;
    bool automapEditingNote_ = false;
    std::string automapNoteDraft_;
    struct ActiveProjectile {
        int thingIdx = -1;
        int x = 0, y = 0, dir = 0;
        int power = 0;
        int school = 0;
        int stepsLeft = 4;
        bool isTrap = false;
        uint32_t accumMs = 0;
        std::string spellName;
    };
    std::vector<ActiveProjectile> projectiles_;

    uint32_t doorAnimAccumMs_ = 0;
    int exertionPoints_ = 0;       // Exact ANVIL.EXE [0x78513] exertion/fatigue points
    uint32_t exertionDecayMs_ = 0; // Exact ANVIL.EXE [0x78517] countdown before exertion recovers
    uint32_t toastTimerMs_ = 0;
    struct DialogueLine {
        std::string text;
        bool isPlayer = false;
        int voiceIdx = -1;
    };
    std::deque<DialogueLine> dialogueQueue_;
    std::string dialogueNpcText_;      // ANVIL.EXE [0x817a0] (Blue RES.001[1] at y=vars[0x67]=20)
    std::string dialoguePlayerText_;   // ANVIL.EXE [0x81798] (Gold RES.001[0] at y=178)
    bool dialogueSpeaking_ = false;
    bool dialogueCurrentIsPlayer_ = false;
    bool dialoguePendingExit_ = false;
    uint32_t dialogueLineTimerMs_ = 0;
    uint32_t dialogueLineMinMs_ = 0;
    std::string dialogueSlidingTopic_; // ANVIL.EXE [0x817a6] selected topic sliding up to y=37
    int dialogueSlideY_ = 37;
    uint32_t dialogueSlideAccumMs_ = 0;

    // Smooth step transition
    bool stepping_ = false;
    bool stepBack_ = false;
    int stepPhase_ = 0;
    uint32_t stepTimerMs_ = 0;
    int stepDestX_ = 0, stepDestY_ = 0;

    // Smooth 90-degree turn transition (ANVIL.EXE 0x16d50 + 0x14614)
    bool turning_ = false;
    int turnPrimaryDir_ = 0;
    int turnAltDir_ = 0;
    int turnStepIdx_ = 0; // 0..2
    int turnPhases_[3] = {0, 1, 2};
    int turnFinalDir_ = 0;
    uint32_t turnTimerMs_ = 0;

    // Pending overworld destination after travel DFA finishes
    int pendingOutsideNode_ = -1;
    int pendingOutsideHeading_ = -1;
    int pendingDungeonLvl_ = -1;
    int pendingDungeonX_ = 0, pendingDungeonY_ = 0, pendingDungeonDir_ = 0;

    uint32_t attackFlashMs_ = 0;
    bool swingActive_ = false;
    bool swingImpactDone_ = false;
    uint32_t swingResId_ = 0;
    uint16_t swingFrame_ = 0;
    uint16_t swingNumFrames_ = 0;
    uint32_t swingTimerMs_ = 0;
    uint32_t hurtFlashMs_ = 0;

    int mouseX_ = 160, mouseY_ = 100;
    std::deque<std::string> log_;
};
