#include "game.h"
#include "rpg_tables.h"
#include "sys/sys.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

namespace fs = std::filesystem;

static constexpr int DIR_DX[4] = { 0,  1,  0, -1};
static constexpr int DIR_DY[4] = {-1,  0,  1,  0};

// Fallback names if RES.000[733..737] is unavailable (ANVIL.EXE 0x296a2)
static constexpr const char* HERO_NAMES[5] = {
    "Ianmyrth", "Foxwen", "Brice", "Nalu", "Daganoth"
};

static constexpr const char* SKILL_NAMES[11] = {
    "Slashing", "Ranged", "Hacking", "Thrusting",
    "Earth", "Wind", "Fire", "Water", "Lightning", "Flesh", "Void"
};

void Game::setupScriptHost() {
    scriptHost_.playerX = &player_.x;
    scriptHost_.playerY = &player_.y;
    scriptHost_.playerDir = &player_.dir;
    scriptHost_.playerHp = &player_.hp;
    scriptHost_.playerMaxHp = &player_.maxHp;
    scriptHost_.playerSp = &player_.sp;
    scriptHost_.heroIdx = &player_.heroIndex;

    scriptHost_.log = [this](const std::string& s) { logMessage(s); };
    scriptHost_.playSfx = [this](uint16_t idx) { playSfx(idx); };
    scriptHost_.playSpeech = [this](uint16_t idx) { playSpeech(idx); };
    scriptHost_.playDfa = [this](const std::string& fn) {
        playCutscene({fn}, mode_ == GameMode::Dialogue ? GameMode::Dialogue : GameMode::Dungeon);
    };
    scriptHost_.addJournal = [this](int id) { addJournalEntry(id); };
    scriptHost_.learnSpell = [this](int spellId) {
        for (int b = 0; b < 24; ++b) {
            if (RpgTables::BOOK_TO_SPELL[b] == spellId) {
                player_.knownSpells[b] = true;
                // Auto-select first learned spell so it immediately appears in the HUD Spell Orb!
                if (player_.selectedSpellBookIdx < 0 || !player_.knownSpells[player_.selectedSpellBookIdx]) {
                    player_.selectedSpellBookIdx = b;
                }
                logMessage("Learned spell: " + spellName(b));
                break;
            }
        }
    };
    scriptHost_.castTrapSpell = [this](int spellId, int x, int y, int dir) {
        castSpellById(spellId, x, y, dir, true);
    };
    scriptHost_.hasOrTakeItem = [this](uint16_t itemId, bool remove) -> bool {
        if (player_.equippedWeapon == static_cast<int16_t>(itemId)) {
            if (remove) player_.equippedWeapon = -1;
            return true;
        }
        if (player_.equippedArmor == static_cast<int16_t>(itemId)) {
            if (remove) player_.equippedArmor = -1;
            return true;
        }
        if (player_.equippedAmulet == static_cast<int16_t>(itemId)) {
            if (remove) player_.equippedAmulet = -1;
            return true;
        }
        if (heldItem_ == static_cast<int16_t>(itemId)) {
            if (remove) heldItem_ = -1;
            return true;
        }
        auto it = std::find(player_.inventory.begin(), player_.inventory.end(), itemId);
        if (it != player_.inventory.end()) {
            if (remove) player_.inventory.erase(it);
            return true;
        }
        for (auto& kv : player_.containerContents) {
            auto cit = std::find(kv.second.begin(), kv.second.end(), itemId);
            if (cit != kv.second.end()) {
                if (remove) kv.second.erase(cit);
                return true;
            }
        }
        return false;
    };
    scriptHost_.giveItem = [this](uint16_t itemId) {
        player_.inventory.push_back(itemId);
        logMessage(loc_.fmt("log.pickup", {itemName(itemId)}));
    };
    scriptHost_.healFull = [this]() {
        player_.hp = player_.maxHp;
        player_.poisoned = false;
    };
    scriptHost_.damagePlayer = [this](int dmg) {
        if (dmg <= 0) return;
        // Fire Haven / Reflections of the Lake halve magical & trap damage
        if (player_.fireHavenMs > 0 || player_.reflectionsMs > 0) {
            dmg = std::max(1, dmg / 2);
        }
        player_.hp = std::max(0, player_.hp - dmg);
        hurtFlashMs_ = 160;
        if (player_.hp == 0) {
            if (player_.soulLinkMs > 0) {
                player_.soulLinkMs = 0;
                player_.hp = std::max(1, player_.maxHp / 3);
                logMessage("Soul Link saves you from death!");
                return;
            }
            const char* failDfa = hasItemAnywhere(0xBB) ? "failendb.dfa" : "failenda.dfa";
            if (vfs_.exists(failDfa)) playCutscene({failDfa}, GameMode::GameOver);
            else mode_ = GameMode::GameOver;
        }
    };
    scriptHost_.teleportPlayer = [this](int lvl, int x, int y, int dir) {
        logMessage(loc_.tr("log.teleport"));
        if (lvl != player_.levelId && lvl >= 0 && lvl < 32) {
            // Exact ANVIL.EXE 0x204eb: play pit transition DFA p%02d%02d.dfa if present
            char pitDfa[32];
            std::snprintf(pitDfa, sizeof(pitDfa), "p%02d%02d.dfa", player_.levelId, lvl);
            if (vfs_.exists(pitDfa)) {
                pendingDungeonLvl_ = lvl;
                pendingDungeonX_ = x & 63;
                pendingDungeonY_ = y & 63;
                pendingDungeonDir_ = dir & 3;
                playCutscene({pitDfa}, GameMode::Dungeon);
                return;
            }
            playSfx(307); // ANVIL.EXE 0x19bc8: 284 + 0x17 teleport SFX
            enterLevel(lvl, x, y, dir);
        } else {
            playSfx(307);
            player_.x = x & 63; player_.y = y & 63; player_.dir = dir & 3;
        }
    };
    scriptHost_.showDialogueLine = [this](const std::string& text, bool isPlayer, int voiceIdx) {
        dialogueQueue_.push_back({text, isPlayer, voiceIdx});
        if (!dialogueSpeaking_) advanceDialogueQueue();
    };
    scriptHost_.waitDialogueMs = [this](uint32_t ms) {
        if (dialogueSpeaking_) dialogueLineMinMs_ += ms;
    };
    scriptHost_.setNpcFrame = [this](uint8_t stateIdx) {
        // Exact ANVIL.EXE 0x20ecc..0x20f38: EncounterVM opcode 0x11 sets NPC AnimScript state (0..9)
        int fx = (player_.x + DIR_DX[player_.dir]) & 63;
        int fy = (player_.y + DIR_DY[player_.dir]) & 63;
        uint16_t cur = level_.headAt(fx, fy);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            auto& t = level_.things[cur];
            if (t.type == Thing::TYPE_NPC && t.param < level_.monsters.size()) {
                auto& m = level_.monsters[t.param];
                uint16_t scriptIdx = static_cast<uint16_t>(52 + m.monsterType);
                auto it = animScripts_.find(scriptIdx);
                if (it == animScripts_.end()) {
                    AnimScript as;
                    as.load(res_, scriptIdx);
                    it = animScripts_.emplace(scriptIdx, std::move(as)).first;
                }
                const auto& as = it->second;
                if (!as.rawBytecode.empty() && stateIdx < 10) {
                    m.animPos = as.stateOffsets[stateIdx];
                    if (m.animPos < as.rawBytecode.size()) {
                        int8_t v = as.rawBytecode[m.animPos];
                        if (v >= 0) {
                            bool flip = (v >= 100);
                            t.frame = static_cast<uint8_t>(flip ? (v - 100) : v);
                            t.flags = (t.flags & ~0x04u) | (flip ? 0x04u : 0u);
                        }
                    }
                    if (t.resId == makeResId(3, 0x3A) && stateIdx == 3) {
                        m.overlayResId = t.resId;
                        m.overlayFrame = t.frame;
                        t.frame = 6;
                    }
                }
                break;
            }
            cur = t.next;
        }
    };
    scriptHost_.despawnCurrentNpc = [this](int /*encId*/) {
        int fx = (player_.x + DIR_DX[player_.dir]) & 63;
        int fy = (player_.y + DIR_DY[player_.dir]) & 63;
        uint16_t cur = level_.headAt(fx, fy);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            uint16_t nxt = level_.things[cur].next;
            if (level_.things[cur].type == Thing::TYPE_NPC) {
                level_.unlinkThing(cur);
                level_.things[cur].type = Thing::TYPE_FREE;
                break;
            }
            cur = nxt;
        }
    };
    scriptHost_.killPlayer = [this]() {
        player_.hp = 0;
        mode_ = GameMode::GameOver;
    };
    scriptHost_.onEndEncounter = [this]() {
        if (dialogueSpeaking_ || !dialogueQueue_.empty()) {
            // Let queued farewell/exit speech lines finish playing before closing dialogue!
            dialoguePendingExit_ = true;
            return;
        }
        dialoguePendingExit_ = false;
        dialogueNpcText_.clear();
        dialoguePlayerText_.clear();
        dialogueSlidingTopic_.clear();
        mode_ = GameMode::Dungeon;
        renderer_.onLevelLoaded(level_);
    };

    triggerVm_.init(&level_, &res_, &anvilDat_, &scriptHost_);
    encounterVm_.init(&anvilDat_, &res_, &triggerVm_, &scriptHost_);
}

bool Game::init(const std::string& dataDir, bool skipIntro, int startLevel, const std::string& lang) {
    loc_.init(dataDir, lang);

    if (!vfs_.init(dataDir)) {
        std::fprintf(stderr, "Error: Could not open game data directory '%s'\n", dataDir.c_str());
        return false;
    }
    if (!res_.init(&vfs_)) {
        std::fprintf(stderr, "Error: Could not initialize RES.000..RES.009 archives\n");
        return false;
    }
    if (!anvilDat_.load(vfs_)) {
        std::fprintf(stderr, "Warning: Could not load ANVIL.DAT (overworld/encounters unavailable)\n");
    }

    if (const auto* f = res_.get(1, 2))   fontSmall_.parse(*f);
    if (const auto* f = res_.get(1, 0))   fontLarge_.parse(*f);
    if (const auto* f = res_.get(1, 1))   fontBlue_.parse(*f);
    if (const auto* f = res_.get(1, 3))   fontJournal_.parse(*f); // Exact ANVIL.EXE 0x3192a: RES.001[3]
    if (const auto* f = res_.get(1, 224)) fontSpellbook_.parse(*f);
    if (const auto* f = res_.get(1, 6))   fontOrange_.parse(*f);
    if (const auto* f = res_.get(1, 32))  fontGold_.parse(*f);
    if (const auto* f = res_.get(1, 33))  fontWhite_.parse(*f);
    if (const auto* f = res_.get(1, 199)) fontSaveNormal_.parse(*f);
    if (const auto* f = res_.get(1, 200)) fontSaveSel_.parse(*f);
    if (const auto* f = res_.get(1, 5))   fontScroll_.parse(*f);
    if (const auto* f = res_.get(1, 227)) fontPlaque_.parse(*f);
    if (const auto* f = res_.get(1, 226)) fontSubtitle_.parse(*f);
    if (const auto* c = res_.get(1, 8)) {
        if (cursorGr_.parse(*c)) {
            cursorGr_.decodeFrame(0, cursorFrame_);
            cursorHotspot_ = cursorGr_.hotspot(0);
        }
    }

    if (!video_.init("Anvil of Dawn", 3)) {
        std::fprintf(stderr, "Error: Failed to initialize video backend: %s\n", sysGetLastError());
        return false;
    }
    audio_.init();
    renderer_.init(&res_, &video_);
    setupScriptHost();

    if (const D3GR* pal = renderer_.getD3GR(makeResId(1, 25))) {
        video_.setPaletteFromD3GR(*pal);
    }
    loadOptions();
    sysSetCursorVisible(false);

    running_ = true;

    if (startLevel >= 0) {
        startNewGame(0);
        enterLevel(startLevel);
    } else if (!skipIntro) {
        startIntroSequence();
    } else {
        mode_ = GameMode::TitleMenu;
        playMusic(57);
    }
    return true;
}

bool Game::runSelfTest(const std::string& dumpDir) {
    std::printf("[SelfTest] VFS dataDir: %s\n", vfs_.dataDir().c_str());
    for (int i = 0; i < 10; ++i) {
        std::printf("  RES.%03d: %u entries\n", i, res_.entryCount(i));
    }
    std::printf("  ANVIL.DAT: %zu vars, %zu outside nodes, %zu encounters\n",
                anvilDat_.vars.size(), anvilDat_.outside.size(), anvilDat_.encounters.size());

    int okLevels = 0;
    for (int lid = 0; lid < 32; ++lid) {
        DungeonLevel tmp;
        if (tmp.load(vfs_, lid)) ++okLevels;
    }
    DungeonLevel aod99;
    bool ok99 = aod99.load(vfs_, 99);
    std::printf("  LEVELS.DAT: %d/32 levels loaded, AOD99.LVL=%s\n", okLevels, ok99 ? "OK" : "FAIL");

    bool okL0 = level_.load(vfs_, 0);
    int okFrames = 0;
    if (okL0) {
        if (const D3GR* w = renderer_.getD3GR(level_.tilesetBaseRes())) {
            D3GRFrame fr;
            for (uint16_t i = 0; i < w->numFrames(); ++i) {
                if (w->decodeFrame(i, fr)) ++okFrames;
            }
            std::printf("  D3GR tileset %d wall frames decoded: %d/%u\n", level_.tilesetId, okFrames, w->numFrames());
        }
    }

    DfaPlayer testDfa;
    bool okDfa = false;
    int dfaFrames = 0;
    if (testDfa.open(vfs_, &res_, nullptr, "01CZZ.DFA")) {
        okDfa = true;
        while (!testDfa.isFinished() && dfaFrames < 5) {
            if (!testDfa.stepFrame(video_)) break;
            ++dfaFrames;
        }
        testDfa.close();
    }
    std::printf("  DFA 01CZZ.DFA: %s (%d test frames decoded)\n", okDfa ? "OK" : "FAIL", dfaFrames);

    // Test Level Trigger VM on level 0
    triggerVm_.execTrigger(0);

    // Test Encounter Dialogue VM on encounter 0 (greeting + visible topics + end)
    bool okEnc = encounterVm_.startEncounter(0);
    auto topics = encounterVm_.visibleTopics();
    std::printf("  EncounterVM[0]: %s (%zu visible topics)\n",
                okEnc ? "OK" : "FAIL", topics.size());
    if (okEnc) {
        dialogueQueue_.clear();
        dialogueSpeaking_ = false;
        dialoguePendingExit_ = false;
        encounterVm_.endEncounter();
    }

    // Test AnimScript parser on monster 0 (RES.000[2])
    AnimScript testAnim;
    bool okAnim = testAnim.load(res_, 2);
    std::printf("  AnimScript RES.000[2]: %s (%zu states)\n", okAnim ? "OK" : "FAIL", testAnim.states.size());

    // Test Smooth 90-degree Turn Renderer
    bool okTurn = false;
    if (okL0) {
        int sx, sy, sd;
        level_.findStartCell(sx, sy, sd);
        renderer_.onLevelLoaded(level_);
        renderer_.renderTurnView(level_, sx, sy, sd, (sd + 3) & 3, 1);
        int nzTurn = 0;
        for (int i = 0; i < Video::SCREEN_W * Video::SCREEN_H; ++i) if (video_.fb()[i] != 0) ++nzTurn;
        okTurn = (nzTurn > 10000);
        std::printf("  Smooth Turn render test: %d non-zero pixels (%s)\n", nzTurn, okTurn ? "OK" : "FAIL");

        renderer_.renderView(level_, sx, sy, sd, 0);
        int nonZero = 0;
        for (int i = 0; i < Video::SCREEN_W * Video::SCREEN_H; ++i) if (video_.fb()[i] != 0) ++nonZero;
        std::printf("  Dungeon render test (L0 @ %d,%d dir=%d): %d non-zero pixels\n", sx, sy, sd, nonZero);
        if (!dumpDir.empty()) {
            // Match exact DOSBox Grand Palace Halls start: Level 0 @ (14,10) facing North (0)
            player_.heroIndex = 2; // Brice (center warrior, matching DOSBox capture)
            player_.name = res_.getString(735);
            if (player_.name.empty()) player_.name = HERO_NAMES[2];
            readHeroPresetStats(2, player_.strength, player_.stamina, player_.agility, player_.power);
            player_.maxHp = player_.hp = (player_.strength + player_.stamina) * 10; // ANVIL.EXE 0x29119
            player_.maxSp = player_.sp = player_.power * 100;                       // ANVIL.EXE 0x2915d
            player_.x = 14; player_.y = 10; player_.dir = 0;
            player_.inventory = {0x08, 0x7B, 0x7C, 0x44, 0x1D};
            renderer_.renderView(level_, 14, 10, 0, 0);
            renderHud();
            video_.savePpm(dumpDir + "/dungeon_p0.ppm");

            // Chest at (14,11) viewed from (14,10) facing South (dir=2, matching DOSBox 10_turn_south.png)
            player_.dir = 2;
            renderer_.renderView(level_, 14, 9, 2, 0);
            video_.savePpm(dumpDir + "/chest_fwd2.ppm");
            renderer_.renderView(level_, 14, 10, 2, 0);
            renderHud();
            video_.savePpm(dumpDir + "/chest_fwd1.ppm");

            // Level 0 Door/Stairs at (17,10) viewed from (16,10) facing East (dir=1)
            renderer_.renderView(level_, 16, 10, 1, 0);
            video_.savePpm(dumpDir + "/door_l0.ppm");

            // Level 0 Soldier NPC at (14,6) viewed from (14,7) facing North (dir=0)
            initLevelNpcs();
            renderer_.renderView(level_, 14, 7, 0, 0);
            renderHud();
            video_.savePpm(dumpDir + "/soldier_l0.ppm");

            // If user save00/save01 exist, verify chest stability & NPC 5 rendering
            if (loadGame(0)) {
                int aliveMon = 0, deadMon = 0;
                for (const auto& m : level_.monsters) {
                    if (!m.isNpc) { if (m.active) ++aliveMon; else ++deadMon; }
                }
                std::printf("  Save00 L%d monsters: %d alive, %d dead (restored from 1LVL)\n",
                            level_.levelId, aliveMon, deadMon);
                renderer_.renderView(level_, player_.x, player_.y, player_.dir, 0);
                renderHud();
                video_.savePpm(dumpDir + "/save0_t0.ppm");
                for (int k = 0; k < 15; ++k) updateDoorAnimations(100);
                renderer_.renderView(level_, player_.x, player_.y, player_.dir, 0);
                renderHud();
                video_.savePpm(dumpDir + "/save0_t1500.ppm");
            }
            if (loadGame(1)) {
                renderer_.renderView(level_, player_.x, player_.y, player_.dir, 0);
                renderHud();
                video_.savePpm(dumpDir + "/save1_npc.ppm");
            }
            enterLevel(0, 14, 7, 0);

            // Smooth walk phases 1, 2, 3 from (14,10) facing North
            for (int sp = 1; sp <= 3; ++sp) {
                renderer_.renderView(level_, 14, 10, 0, sp);
                video_.savePpm(dumpDir + "/step_p" + std::to_string(sp) + ".ppm");
            }

            // Level 1 dungeon view (monsters + torches + dungeon tileset)
            DungeonLevel lvl1;
            if (lvl1.load(vfs_, 1)) {
                int l1x, l1y, l1d;
                lvl1.findStartCell(l1x, l1y, l1d);
                renderer_.onLevelLoaded(lvl1);
                renderer_.renderView(lvl1, l1x, l1y, l1d, 0);
                renderHud();
                video_.savePpm(dumpDir + "/level1_start.ppm");
                renderer_.onLevelLoaded(level_);
            }

            // Smooth 90-degree turn frames (with dungeon palette still active!)
            for (int tp = 0; tp < 3; ++tp) {
                renderer_.renderTurnView(level_, sx, sy, sd, (sd + 3) & 3, tp);
                video_.savePpm(dumpDir + "/turn_p" + std::to_string(tp) + ".ppm");
            }

            // Hero select hovering Hero 2 (Brice, matching DOSBox 06_after_hero.png!)
            mode_ = GameMode::HeroSelect;
            heroHover_ = 2;
            heroSelected_ = 2;
            heroDetailOpen_ = false;
            heroCustomizeMode_ = false;
            heroAnimActive_ = false;
            renderHeroSelect();
            video_.savePpm(dumpDir + "/heroes_h0.ppm");

            // Hero More Detail overlay (exact ANVIL.EXE 0x29757..0x29833)
            heroDetailOpen_ = true;
            renderHeroSelect();
            video_.savePpm(dumpDir + "/heroes_detail.ppm");
            heroDetailOpen_ = false;
            mode_ = GameMode::Dungeon;

            // Save/Load screen opened from Title Menu (verify RES.001[25] palette overrides RES.001[202]!)
            renderTitleMenu();
            saveLoadFromTitle_ = true;
            renderSaveLoad();
            video_.savePpm(dumpDir + "/saveload.ppm");
            saveLoadFromTitle_ = false;

            // Automap
            if (const D3GR* parch = renderer_.getD3GR(makeResId(1, 83))) {
                if (parch->palette().present) video_.setPaletteFromD3GR(*parch);
                D3GRFrame f;
                if (parch->decodeFrame(0, f)) video_.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
            }
            renderer_.renderAutomap(level_, sx, sy, sd);
            renderMiniViewport(276, 2, 42, 24);
            video_.savePpm(dumpDir + "/automap.ppm");

            // Inventory
            renderInventory();
            video_.savePpm(dumpDir + "/inventory.ppm");

            // Spellbook (exact ANVIL.EXE 0x31e6c..0x320ee: RES.001[84] + RES.001[222] + RES.001[224])
            player_.knownSpells[0] = true;
            player_.selectedSpellBookIdx = 0;
            renderSpellbook();
            video_.savePpm(dumpDir + "/spellbook.ppm");
            player_.selectedSpellBookIdx = -1;

            // Journal (exact ANVIL.EXE 0x31920..0x31aff: RES.001[82] + RES.001[3], no HUD)
            player_.journal = {1};
            journalPage_ = 0;
            renderJournal();
            video_.savePpm(dumpDir + "/journal.ppm");
            player_.journal.clear();

            // Illustrated Spell Scroll Reader test (ANVIL.EXE 0x325b8: RES.001[83] + RES.001[223][1] + RES.001[5])
            openScrollReader(0x45, GameMode::Dungeon);
            renderScrollReader();
            video_.savePpm(dumpDir + "/scroll_reader.ppm");
            mode_ = GameMode::Dungeon;

            // Stairs transition DFA test (S0001.DFA frame 12)
            {
                DfaPlayer stairDfa;
                if (stairDfa.open(vfs_, &res_, nullptr, "s0001.dfa")) {
                    for (int i = 0; i < 12 && !stairDfa.isFinished(); ++i) stairDfa.stepFrame(video_);
                    stairDfa.render(video_, nullptr);
                    video_.savePpm(dumpDir + "/stairs_dfa.ppm");
                    stairDfa.close();
                }
            }

            // Options modal (RES.001[31]) & Dialogue overlay (ANVIL.EXE 0x35ee8..0x35fe5: RES.001[79] + portrait + topics + subtitles)
            renderer_.onLevelLoaded(level_);
            renderer_.renderView(level_, 14, 7, 0, 0);
            encounterVm_.startEncounter(2); // Armorer Tal: unlocks Greet + News topics
            dialogueQueue_.clear();
            dialogueSpeaking_ = false;
            dialogueSlidingTopic_.clear();
            dialogueNpcText_ = "With apologies from my Lady, you may not. No one may take this passage today.";
            dialoguePlayerText_.clear();
            renderDialogue();
            video_.savePpm(dumpDir + "/dialogue.ppm");
            dialogueNpcText_.clear();
            dialoguePlayerText_.clear();
            dialoguePendingExit_ = false;
            encounterVm_.endEncounter();

            renderer_.renderView(level_, 14, 10, 0, 0);
            renderOptions();
            video_.savePpm(dumpDir + "/options.ppm");

            // Save/Load screen (RES.001[198] + RES.001[199]/[200]) & Level-Up screen (RES.001[31])
            saveLoadFromTitle_ = false;
            renderSaveLoad();
            video_.savePpm(dumpDir + "/saveload.ppm");

            renderer_.renderView(level_, 14, 10, 0, 0);
            player_.skillPoints = 4;
            renderLevelUp();
            video_.savePpm(dumpDir + "/levelup.ppm");
            player_.skillPoints = 0;

            // Multi-tileset verification across Levels 2, 5, 10
            for (int testLid : {2, 5, 10}) {
                DungeonLevel tl;
                if (tl.load(vfs_, testLid)) {
                    int tx, ty, td;
                    tl.findStartCell(tx, ty, td);
                    renderer_.onLevelLoaded(tl);
                    renderer_.renderView(tl, tx, ty, td, 0);
                    renderHud();
                    video_.savePpm(dumpDir + "/level" + std::to_string(testLid) + ".ppm");
                }
            }
            renderer_.onLevelLoaded(level_);

            // Overworld
            player_.outsideNode = 1; player_.outsideHeading = 0;
            renderOutside();
            video_.savePpm(dumpDir + "/overworld.ppm");

            // C++ DfaPlayer test on LOGOS.DFA (frame 80) and INTROA.DFA (frame 150)
            DfaPlayer auditDfa;
            if (auditDfa.open(vfs_, &res_, nullptr, "LOGOS.DFA")) {
                for (int i = 0; i < 80 && !auditDfa.isFinished(); ++i) auditDfa.stepFrame(video_);
                auditDfa.render(video_, nullptr);
                video_.savePpm(dumpDir + "/cpp_logos_f80.ppm");
                auditDfa.close();
            }
            if (auditDfa.open(vfs_, &res_, nullptr, "INTROA.DFA")) {
                for (int i = 0; i < 150 && !auditDfa.isFinished(); ++i) auditDfa.stepFrame(video_);
                auditDfa.render(video_, nullptr);
                video_.savePpm(dumpDir + "/cpp_introa_f150.ppm");
                auditDfa.close();
            }
        }
    }

    std::string s122 = res_.getString(122);
    std::printf("  RES.000[122]: \"%s\"\n", s122.c_str());
    std::printf("  Loc hero.prompt: \"%s\"\n", loc_.fmt("hero.prompt", {"Tarek"}).c_str());
    std::printf("  Sample item[8] name: \"%s\" (weight=%u)\n", itemName(8).c_str(), RpgTables::ITEM_WEIGHT[8]);
    std::printf("  Sample spell[0] name: \"%s\" (SP=%d)\n", spellName(0).c_str(), RpgTables::SPELL_SP_COST[RpgTables::BOOK_TO_SPELL[0]]);

    return okLevels == 32 && ok99 && okFrames > 0 && okDfa && okEnc && okAnim && okTurn;
}

int Game::rollDice(const char* diceStr) {
    if (!diceStr || !diceStr[0]) return 0;
    int count = 0, sides = 0;
    if (std::sscanf(diceStr, "%dd%d", &count, &sides) != 2 || count <= 0 || sides <= 0) return 0;
    int sum = 0;
    for (int i = 0; i < count; ++i) sum += (std::rand() % sides) + 1;
    return sum;
}

std::string Game::itemName(uint16_t itemId) {
    std::string s = res_.getString(static_cast<uint16_t>(0x02FC + itemId));
    return s.empty() ? ("Item #" + std::to_string(itemId)) : s;
}

std::string Game::spellName(int bookIdx) {
    if (bookIdx < 0 || bookIdx >= 24) return "Spell";
    std::string s = res_.getString(static_cast<uint16_t>(0x028D + bookIdx));
    return s.empty() ? loc_.tr("spell." + std::to_string(bookIdx % 3)) : s;
}

int Game::totalCarryWeight() const {
    int total = 0;
    if (player_.equippedWeapon >= 0 && player_.equippedWeapon < 250) total += RpgTables::ITEM_WEIGHT[player_.equippedWeapon];
    if (player_.equippedArmor >= 0 && player_.equippedArmor < 250) total += RpgTables::ITEM_WEIGHT[player_.equippedArmor];
    if (player_.equippedAmulet >= 0 && player_.equippedAmulet < 250) total += RpgTables::ITEM_WEIGHT[player_.equippedAmulet];
    for (uint16_t id : player_.inventory) {
        if (id < 250) total += RpgTables::ITEM_WEIGHT[id];
    }
    for (const auto& kv : player_.containerContents) {
        for (uint16_t id : kv.second) {
            if (id < 250) total += RpgTables::ITEM_WEIGHT[id];
        }
    }
    return total;
}

int Game::exertionPenalty() const {
    // Exact ANVIL.EXE 0x1d07b..0x1d0d5: exertionPoints / (stamina * 25) reduces Agility & Strength
    if (exertionPoints_ <= 0) return 0;
    int divisor = std::max(1, player_.stamina * 25);
    int rawPen = exertionPoints_ / divisor;
    int maxPen = std::max(0, std::min(player_.strength, player_.agility) - 1);
    return std::min(rawPen, maxPen);
}

int Game::effectiveStrength() const {
    int v = player_.strength;
    if (player_.equippedAmulet == 0x97 || player_.equippedAmulet == 0xA1) v += 1;
    else if (player_.equippedAmulet == 0x98) v += 2;
    if (player_.strengthBuffMs > 0) v += 4;
    return std::max(1, v - exertionPenalty());
}

int Game::effectiveStamina() const {
    int v = player_.stamina;
    if (player_.equippedAmulet == 0x99 || player_.equippedAmulet == 0xA1) v += 1;
    else if (player_.equippedAmulet == 0x9A) v += 2;
    if (player_.staminaBuffMs > 0) v += 4;
    return v;
}

int Game::effectiveAgility() const {
    int v = player_.agility;
    if (player_.equippedAmulet == 0x9B) v += 1;
    else if (player_.equippedAmulet == 0x9C) v += 2;
    if (player_.agilityBuffMs > 0) v += 4;
    return std::max(1, v - exertionPenalty());
}

int Game::effectivePower() const {
    int v = player_.power;
    if (player_.equippedAmulet == 0x9D) v += 1;
    else if (player_.equippedAmulet == 0x9E) v += 2;
    return v;
}

int Game::effectiveAC() const {
    int ac = (player_.equippedArmor >= 0 && player_.equippedArmor < 8) ? RpgTables::ARMOR_AC[player_.equippedArmor] : 0;
    if (player_.graniteWardMs > 0) ac += 6;
    if (player_.equippedAmulet == 0x9F) ac += 4; // Amulet of Protection
    return ac;
}

bool Game::hasItemAnywhere(uint16_t itemId) const {
    if (player_.equippedWeapon == static_cast<int16_t>(itemId) ||
        player_.equippedArmor == static_cast<int16_t>(itemId) ||
        player_.equippedAmulet == static_cast<int16_t>(itemId) ||
        heldItem_ == static_cast<int16_t>(itemId)) return true;
    if (std::find(player_.inventory.begin(), player_.inventory.end(), itemId) != player_.inventory.end()) return true;
    for (const auto& kv : player_.containerContents) {
        if (std::find(kv.second.begin(), kv.second.end(), itemId) != kv.second.end()) return true;
    }
    return false;
}

void Game::openScrollReader(uint16_t itemId, GameMode returnMode) {
    scrollReaderIsPlaque_ = false;
    scrollReaderIllustFrame_ = -1;
    scrollReaderReturnMode_ = returnMode;
    if (itemId >= 0x44 && itemId <= 0x51) {
        int idx = static_cast<int>(itemId - 0x44);
        scrollReaderIllustFrame_ = idx; // RES.001[223] frame 0..13 (ANVIL.EXE 0x325eb)
        scrollReaderText_ = res_.getString(static_cast<uint16_t>(0x023C + idx));
    } else if (itemId >= 0x52 && itemId <= 0x6A) {
        scrollReaderText_ = res_.getString(static_cast<uint16_t>(0x017A + itemId));
    } else {
        scrollReaderText_ = res_.getString(static_cast<uint16_t>(0x03F8 + itemId));
    }
    if (scrollReaderText_.empty()) scrollReaderText_ = itemName(itemId);
    mode_ = GameMode::ScrollReader;
}

void Game::openPlaqueReader(uint16_t textResIdx, GameMode returnMode) {
    scrollReaderIsPlaque_ = true;
    scrollReaderIllustFrame_ = -1;
    scrollReaderReturnMode_ = returnMode;
    scrollReaderText_ = res_.getString(textResIdx);
    mode_ = GameMode::ScrollReader;
}

void Game::addJournalEntry(int id) {
    if (id <= 0) return;
    if (std::find(player_.journal.begin(), player_.journal.end(), id) == player_.journal.end()) {
        player_.journal.push_back(id);
        std::string txt = res_.getString(static_cast<uint16_t>(0x02A7 + id));
        if (!txt.empty()) logMessage("Journal: " + txt.substr(0, 36));
    }
}

void Game::startIntroSequence() {
    playCutscene({"logos.dfa", "introa.dfa", "introb.dfa", "introc.dfa", "introd.dfa",
                  "introe.dfa", "introf.dfa", "introh.dfa", "introi.dfa"}, GameMode::TitleMenu);
}

void Game::playCutscene(const std::vector<std::string>& files, GameMode nextMode) {
    cutsceneQueue_ = files;
    cutsceneIdx_ = 0;
    cutsceneNextMode_ = nextMode;
    mode_ = GameMode::Intro;
    advanceCutscene();
}

void Game::advanceCutscene() {
    dfa_.close();
    while (cutsceneIdx_ < cutsceneQueue_.size()) {
        std::string f = cutsceneQueue_[cutsceneIdx_++];
        if (dfa_.open(vfs_, &res_, &audio_, f)) {
            dfaStartTick_ = sysGetTicksMs();
            dfa_.stepFrame(video_);
            return;
        }
    }
    audio_.stopAllPcm();

    // Apply any deferred overworld or dungeon transition after travel DFA finishes
    if (pendingDungeonLvl_ >= 0) {
        int lid = pendingDungeonLvl_;
        pendingDungeonLvl_ = -1;
        if (lid == player_.levelId) {
            // Intra-level stairs (e.g. s00001.dfa): keep current level state, just move player & restore palette
            player_.x = pendingDungeonX_ & 63;
            player_.y = pendingDungeonY_ & 63;
            player_.dir = pendingDungeonDir_ & 3;
            stepping_ = false;
            stepPhase_ = 0;
            mode_ = GameMode::Dungeon;
            renderer_.onLevelLoaded(level_);
        } else {
            enterLevel(lid, pendingDungeonX_, pendingDungeonY_, pendingDungeonDir_);
        }
        return;
    }
    if (pendingOutsideNode_ >= 0) {
        player_.outsideNode = pendingOutsideNode_;
        if (pendingOutsideHeading_ >= 0) player_.outsideHeading = pendingOutsideHeading_;
        pendingOutsideNode_ = -1;
        pendingOutsideHeading_ = -1;
    }

    mode_ = cutsceneNextMode_;
    if (const D3GR* pal = renderer_.getD3GR(makeResId(1, 25))) {
        video_.setPaletteFromD3GR(*pal);
    }
    if (mode_ == GameMode::TitleMenu) {
        playMusic(57);
    } else if (mode_ == GameMode::Dungeon) {
        renderer_.onLevelLoaded(level_);
    }
}

void Game::readHeroPresetStats(int heroIdx, int& str, int& sta, int& agi, int& pwr, int mode) {
    // Exact ANVIL.EXE 0x29e88..0x29ea8: RES.000[1] stores 5 heroes * 8 bytes (mode 0 = preset [0..3], mode 1 = custom_base [4..7])
    int h = std::clamp(heroIdx, 0, 4);
    int off = h * 8 + (mode ? 4 : 0);
    if (const auto* data = res_.get(0, 1); data && data->size() >= static_cast<size_t>(off + 4)) {
        str = (*data)[off + 0];
        sta = (*data)[off + 1];
        agi = (*data)[off + 2];
        pwr = (*data)[off + 3];
        return;
    }
    str = 8; sta = 7; agi = 4; pwr = 1;
}

void Game::startNewGame(int heroIdx) {
    player_ = PlayerState{};
    player_.heroIndex = std::clamp(heroIdx, 0, 4);
    if (heroCustomizeMode_ && !heroCustomName_.empty()) {
        player_.name = heroCustomName_;
    } else {
        player_.name = res_.getString(static_cast<uint16_t>(733 + player_.heroIndex));
        if (player_.name.empty()) player_.name = HERO_NAMES[player_.heroIndex];
    }
    if (heroCustomizeMode_ && heroBonusPoints_ == 0) {
        player_.strength = heroCustomStats_[0];
        player_.stamina  = heroCustomStats_[1];
        player_.agility  = heroCustomStats_[2];
        player_.power    = heroCustomStats_[3];
    } else {
        readHeroPresetStats(player_.heroIndex, player_.strength, player_.stamina, player_.agility, player_.power, 0);
    }
    heroDetailOpen_ = false;
    heroCustomizeMode_ = false;
    heroCustomName_.clear();
    openContainerId_ = -1;
    player_.maxHp = player_.hp = (player_.strength + player_.stamina) * 10; // ANVIL.EXE 0x29119
    player_.maxSp = player_.sp = player_.power * 100;                       // ANVIL.EXE 0x2915d
    player_.weaponSkills.fill(1); // ANVIL.EXE 0x29153
    player_.magicSchools.fill(1); // ANVIL.EXE 0x2913f
    // Exact ANVIL.EXE 0x290e2..0x29114: new game starts with empty hands & empty inventory (matching DOSBox 08_check & 12_inventory!)
    player_.equippedWeapon = -1;
    player_.equippedArmor = -1;
    player_.inventory.clear();
    player_.knownSpells.fill(false);
    player_.knownSpells[0] = true;
    player_.knownSpells[1] = true;
    player_.knownSpells[2] = true;
    player_.selectedSpellBookIdx = -1; // Start with empty spell hand (matching DOSBox 08_check.png)
    addJournalEntry(732 - 0x02A7); // Initial palace historians' journal entry (RES.000[732])

    log_.clear();
    levelCache_.clear();
    level_.levelId = -1;
    logMessage(loc_.fmt("log.welcome", {player_.name}));
    enterLevel(0, 14, 10, 0); // Grand Palace Halls starting cell facing North toward double doors
}

void Game::enterLevel(int lid, int x, int y, int dir) {
    // Persist current floor's state (dead monsters, opened doors, flipped switches, looted chests)
    if (level_.levelId >= 0 && level_.levelId != lid) {
        levelCache_[level_.levelId] = level_;
    }
    auto it = levelCache_.find(lid);
    if (it != levelCache_.end()) {
        level_ = it->second;
    } else if (!level_.load(vfs_, lid)) {
        logMessage(loc_.fmt("log.level_fail", {std::to_string(lid)}));
        return;
    } else {
        initLevelNpcs();
    }
    player_.levelId = lid;
    if (x < 0 || y < 0) {
        level_.findStartCell(player_.x, player_.y, player_.dir);
    } else {
        player_.x = x & 63;
        player_.y = y & 63;
        player_.dir = (dir >= 0) ? (dir & 3) : 0;
    }
    stepping_ = false;
    turning_ = false;
    stepPhase_ = 0;
    projectiles_.clear();
    renderer_.onLevelLoaded(level_);
    mode_ = GameMode::Dungeon;
    // Exact ANVIL.EXE 0x18500..0x18519: GM track = 34 + LEVEL_MUSIC[levelId]
    int8_t trk = RpgTables::LEVEL_MUSIC[lid % 32];
    if (trk >= 0) playMusic(static_cast<uint16_t>(34 + trk));
    logMessage(loc_.fmt("log.enter_level", {std::to_string(lid), std::to_string(level_.tilesetId)}));
}

void Game::playSfx(uint16_t res009Index) {
    if (const auto* pcm = res_.get(9, res009Index)) {
        audio_.playPcm(pcm->data(), pcm->size(), false, 0.9f, res009Index);
    }
}

void Game::playSfxAt(uint16_t res009Index, int srcX, int srcY) {
    // Exact ANVIL.EXE 0x186f4 + obj2.bin @ 0x652a8 distance-attenuated 3D SFX (Manhattan dist 0..4, >=5 silent)
    static constexpr float DIST_VOL[5] = {0.9f, 0.9f, 0.675f, 0.45f, 0.225f};
    int dist = std::abs(player_.x - (srcX & 63)) + std::abs(player_.y - (srcY & 63));
    if (dist >= 5) return;
    if (const auto* pcm = res_.get(9, res009Index)) {
        audio_.playPcm(pcm->data(), pcm->size(), false, DIST_VOL[dist], res009Index);
    }
}

void Game::playSpeech(uint16_t res007Index) {
    if (const auto* pcm = res_.get(7, res007Index)) {
        audio_.playSpeech(pcm->data(), pcm->size(), 1.0f);
    }
}

void Game::playMusic(uint16_t res008Index) {
    const auto* hmp = res_.get(8, res008Index);
    if (!hmp && res008Index >= 34) hmp = res_.get(8, static_cast<uint16_t>(res008Index - 34));
    if (hmp) audio_.playHmp(hmp->data(), hmp->size(), true);
}

void Game::logMessage(const std::string& msg) {
    log_.push_back(msg);
    while (log_.size() > 3) log_.pop_front();
    toastTimerMs_ = 3200;
}

void Game::useStairs(const Thing& t) {
    // Exact ANVIL.EXE 0x20d2c..0x20de0 Stairs transition:
    // destX = (w1 >> 8) & 63, destY = w1 & 63, destLvl = w2 & 31, preserving player_.dir.
    // Plays s%02d%02d.dfa (inter-level) or s%02d%02d%d.dfa (intra-level, variant = (flags>>4)&1).
    int destX = (t.w1 >> 8) & 63;
    int destY = t.w1 & 63;
    int destLvl = (t.w1 != 0 || t.w2 != 0) ? (static_cast<int>(t.w2) % 32) : ((player_.levelId + 1) % 32);
    int curLvl = player_.levelId;
    stepping_ = false;
    stepPhase_ = 0;
    logMessage(loc_.tr("log.stairs"));

    char dfaName[32];
    if (curLvl != destLvl) {
        std::snprintf(dfaName, sizeof(dfaName), "s%02d%02d.dfa", curLvl, destLvl);
    } else {
        int variant = (t.flags >> 4) & 1;
        std::snprintf(dfaName, sizeof(dfaName), "s%02d%02d%d.dfa", curLvl, curLvl, variant);
    }

    pendingDungeonLvl_ = destLvl;
    pendingDungeonX_ = destX;
    pendingDungeonY_ = destY;
    pendingDungeonDir_ = player_.dir;

    if (vfs_.exists(dfaName)) {
        playCutscene({dfaName}, GameMode::Dungeon);
        return;
    }
    // Fallback if no matching stairs DFA exists
    pendingDungeonLvl_ = -1;
    playSfx(307);
    if (destLvl != curLvl) {
        enterLevel(destLvl, destX, destY, player_.dir);
    } else {
        player_.x = destX;
        player_.y = destY;
    }
}

bool Game::useDungeonExit(const Thing& t) {
    // Exact ANVIL.EXE 0x20a58..0x20d25 Dungeon Exit (runtime type 0x19 = Thing::TYPE_STAIRS, w1 > 0)
    if (t.type != Thing::TYPE_STAIRS || t.w1 == 0) return false;
    stepping_ = false;
    stepPhase_ = 0;

    // 4 special inter-dungeon exits (0x20a74..0x20c08)
    auto startInterDungeon = [&](const char* dfaName, int destLvl, int dx, int dy) {
        pendingDungeonLvl_ = destLvl;
        pendingDungeonX_ = dx;
        pendingDungeonY_ = dy;
        pendingDungeonDir_ = player_.dir;
        if (vfs_.exists(dfaName)) {
            playCutscene({dfaName}, GameMode::Dungeon);
        } else {
            pendingDungeonLvl_ = -1;
            enterLevel(destLvl, dx, dy, player_.dir);
        }
    };
    if (player_.levelId == 6 && t.x == 24 && t.y == 0) { startInterDungeon("wtr2ship.dfa", 8, 32, 46); return true; }
    if (player_.levelId == 8 && t.x == 32 && t.y == 47) { startInterDungeon("ship2wtr.dfa", 6, 24, 1); return true; }
    if (player_.levelId == 11 && t.x == 56 && t.y == 17) { startInterDungeon("tm2cd.dfa", 13, 4, 35); return true; }
    if (player_.levelId == 13 && t.x == 4 && t.y == 36) { startInterDungeon("cd2tm.dfa", 11, 56, 18); return true; }

    // Generic Dungeon-to-Overworld exit (0x20c09..0x20d25):
    // node = w1 & 0xFF, heading = 4 (if 0x46), 10 (if 0x52), else (dir & 3) * 4; DFA = zz%c%02d.dfa
    if (level_.levelId >= 0) levelCache_[level_.levelId] = level_;
    int node = t.w1 & 0xFF;
    int heading = (node == 0x46) ? 4 : ((node == 0x52) ? 10 : ((player_.dir & 3) * 4));
    static constexpr char DIR_HEX[4] = {'0', '4', '8', 'C'};
    char dfaName[32];
    std::snprintf(dfaName, sizeof(dfaName), "zz%c%02d.dfa", DIR_HEX[player_.dir & 3], node);

    pendingOutsideNode_ = node;
    pendingOutsideHeading_ = heading;
    if (vfs_.exists(dfaName)) {
        playCutscene({dfaName}, GameMode::Outside);
    } else {
        player_.outsideNode = node;
        player_.outsideHeading = heading;
        pendingOutsideNode_ = -1;
        pendingOutsideHeading_ = -1;
        mode_ = GameMode::Outside;
    }
    return true;
}

bool Game::useWarpPortal(const Thing& t) {
    // Exact ANVIL.EXE 0x206d2..0x20825 Warp Portals:
    // - RES.003[0x99] (Grand Palace end portal): journal 4 + tokeep.dfa -> Level 3 (Keep) at (34, 11, dir=3)
    // - RES.003[0xC0]: zz836.dfa -> Overworld node 36 (0x24), heading 8
    // - RES.003[0x7A]: wl2ped.dfa -> Overworld node 70 (0x46), heading 8
    if (t.type != Thing::TYPE_PROP) return false;
    if (t.resId == makeResId(3, 0x99)) {
        addJournalEntry(4);
        stepping_ = false;
        stepPhase_ = 0;
        pendingDungeonLvl_ = 3;
        pendingDungeonX_ = 34;
        pendingDungeonY_ = 11;
        pendingDungeonDir_ = 3;
        if (vfs_.exists("tokeep.dfa")) {
            playCutscene({"tokeep.dfa"}, GameMode::Dungeon);
        } else {
            pendingDungeonLvl_ = -1;
            enterLevel(3, 34, 11, 3);
        }
        return true;
    }
    if (t.resId == makeResId(3, 0xC0)) {
        stepping_ = false;
        stepPhase_ = 0;
        pendingOutsideNode_ = 36;
        pendingOutsideHeading_ = 8;
        if (vfs_.exists("zz836.dfa")) {
            playCutscene({"zz836.dfa"}, GameMode::Outside);
        } else {
            player_.outsideNode = 36;
            player_.outsideHeading = 8;
            pendingOutsideNode_ = -1;
            mode_ = GameMode::Outside;
        }
        return true;
    }
    if (t.resId == makeResId(3, 0x7A)) {
        stepping_ = false;
        stepPhase_ = 0;
        pendingOutsideNode_ = 70;
        pendingOutsideHeading_ = 8;
        if (vfs_.exists("wl2ped.dfa")) {
            playCutscene({"wl2ped.dfa"}, GameMode::Outside);
        } else {
            player_.outsideNode = 70;
            player_.outsideHeading = 8;
            pendingOutsideNode_ = -1;
            mode_ = GameMode::Outside;
        }
        return true;
    }
    return false;
}

void Game::tryMove(int fwdStep, int rightStep) {
    if (stepping_ || turning_) return;
    int dx = fwdStep * DIR_DX[player_.dir] + rightStep * DIR_DX[(player_.dir + 1) & 3];
    int dy = fwdStep * DIR_DY[player_.dir] + rightStep * DIR_DY[(player_.dir + 1) & 3];
    int nx = (player_.x + dx) & 63;
    int ny = (player_.y + dy) & 63;

    if (!level_.isWalkable(nx, ny)) {
        uint16_t cur = level_.headAt(nx, ny);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            if (level_.things[cur].type == Thing::TYPE_DOOR && level_.things[cur].state == 0) {
                logMessage(loc_.tr("log.door_closed"));
                return;
            }
            if (level_.things[cur].type == Thing::TYPE_MONSTER && level_.things[cur].state == 0) {
                logMessage(loc_.tr("log.monster_blocks"));
                return;
            }
            cur = level_.things[cur].next;
        }
        return;
    }

    if (fwdStep > 0 && rightStep == 0) {
        stepping_ = true;
        stepBack_ = false;
        stepPhase_ = 1;
        stepTimerMs_ = 0;
        stepDestX_ = nx;
        stepDestY_ = ny;
    } else if (fwdStep < 0 && rightStep == 0) {
        int ox = player_.x, oy = player_.y;
        player_.x = nx;
        player_.y = ny;
        stepping_ = true;
        stepBack_ = true;
        stepPhase_ = 3;
        stepTimerMs_ = 0;
        stepDestX_ = nx;
        stepDestY_ = ny;
        triggerVm_.onCellLeft(ox, oy);
        if (!checkStairsAt(player_.x, player_.y)) {
            triggerVm_.onCellEntered(player_.x, player_.y);
        }
    } else {
        int ox = player_.x, oy = player_.y;
        player_.x = nx;
        player_.y = ny;
        triggerVm_.onCellLeft(ox, oy);
        triggerVm_.onCellEntered(player_.x, player_.y);
    }
    // Note: ANVIL.EXE (0x16e20) plays no footstep SFX on normal movement
}

void Game::turn(int delta) {
    if (stepping_ || turning_) return;
    int newDir = (player_.dir + delta) & 3;
    // ANVIL.EXE 0x16e20 -> 0x16d50:
    // Left turn (delta == -1): primary = old_dir, alt = new_dir, phases 0 -> 1 -> 2
    // Right turn (delta == +1): primary = new_dir, alt = old_dir, phases 2 -> 1 -> 0
    turning_ = true;
    turnStepIdx_ = 0;
    turnTimerMs_ = 0;
    turnFinalDir_ = newDir;
    if (delta < 0) {
        turnPrimaryDir_ = player_.dir;
        turnAltDir_ = newDir;
        turnPhases_[0] = 0; turnPhases_[1] = 1; turnPhases_[2] = 2;
    } else {
        turnPrimaryDir_ = newDir;
        turnAltDir_ = player_.dir;
        turnPhases_[0] = 2; turnPhases_[1] = 1; turnPhases_[2] = 0;
    }
}

int Game::heroAtX(int x) {
    // Exact visual horizontal spans of the 5 champions in RES.001[191..195]
    if (x < 65) return 0;
    if (x < 121) return 1;
    if (x < 195) return 2;
    if (x < 253) return 3;
    return 4;
}

bool Game::checkStairsAt(int x, int y) {
    uint16_t cur = level_.headAt(x, y);
    while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
        const auto& t = level_.things[cur];
        if (t.type == Thing::TYPE_DOOR && (t.w1 != 0 || t.w2 != 0)) {
            useStairs(t);
            return true;
        }
        if (t.type == Thing::TYPE_STAIRS) {
            if (!useDungeonExit(t)) useStairs(t);
            return true;
        }
        if (useWarpPortal(t)) {
            return true;
        }
        cur = t.next;
    }
    return false;
}

void Game::interactAhead() {
    int fx = (player_.x + DIR_DX[player_.dir]) & 63;
    int fy = (player_.y + DIR_DY[player_.dir]) & 63;

    // 1. Check stairs / floor portals directly ahead first
    if (checkStairsAt(fx, fy)) return;

    // 2. Check chest prop (exact ANVIL.EXE 0x17c09..0x17c22: ONLY RES.003[0x70..0x74], propId 3..7!) or loose items on (fx, fy)
    {
        bool foundChest = false;
        bool openedChest = false;
        int pickedCount = 0;
        std::string lastPicked;
        uint16_t cur = level_.headAt(fx, fy);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            auto& t = level_.things[cur];
            uint16_t nxt = t.next;
            if (t.type == Thing::TYPE_PROP) {
                // Wall Plaque / Inscription prop (ANVIL.EXE 0x34738 -> 0x34144)
                if (t.param >= 0x01CC && t.param <= 0x01E4) {
                    playSfx(1);
                    openPlaqueReader(t.param, GameMode::Dungeon);
                    return;
                }
                int propId = (resFileNum(t.resId) == 3) ? (static_cast<int>(resIndex(t.resId)) - 0x6D) : -1;
                if (propId >= 3 && propId <= 7) {
                    foundChest = true;
                    if (t.state == 0) {
                        t.state = 1; // triggers open animation in updateDoorAnimations()
                        if (t.frame == 0) t.frame = 1; // Exact ANVIL.EXE 0x1a8b7: props advance when frame > 0
                        openedChest = true;
                    }
                }
            } else if (t.type == Thing::TYPE_ITEM) {
                player_.inventory.push_back(t.param);
                lastPicked = itemName(t.param);
                level_.unlinkThing(cur);
                t.type = Thing::TYPE_FREE;
                ++pickedCount;
            }
            cur = nxt;
        }
        if (foundChest || pickedCount > 0) {
            if (openedChest) playSfx(288); // Exact ANVIL.EXE 0x1a030: RES.009[0x120] chest open SFX
            else if (pickedCount > 0) playSfx(2); // item pickup SFX
            if (pickedCount > 1) {
                logMessage(loc_.fmt("log.chest_loot", {lastPicked + " (+" + std::to_string(pickedCount - 1) + ")"}));
            } else if (pickedCount == 1) {
                logMessage(loc_.fmt("log.pickup", {lastPicked}));
            } else if (foundChest) {
                // Exact ANVIL.EXE 0x19ff3..0x1a00b: play empty-chest monologue (32 on Level 11, else 3)
                triggerVm_.playHeroMonologue(player_.levelId == 11 ? 32 : 3);
                logMessage(loc_.tr("log.chest_empty"));
            }
            if (pickedCount > 0) triggerVm_.onCellLeft(fx, fy);
            return;
        }
    }

    for (auto [tx, ty] : std::initializer_list<std::pair<int,int>>{{player_.x, player_.y}, {fx, fy}}) {
        uint16_t cur = level_.headAt(tx, ty);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            auto& t = level_.things[cur];
            uint16_t nxt = t.next;
            if (t.type == Thing::TYPE_ITEM) {
                player_.inventory.push_back(t.param);
                level_.unlinkThing(cur);
                t.type = Thing::TYPE_FREE;
                logMessage(loc_.fmt("log.pickup", {itemName(t.param)}));
                playSfx(2); // ANVIL.EXE 0x19358: RES.009[2] item pickup/drop
                triggerVm_.onCellLeft(tx, ty);
                return;
            }
            if ((t.type == Thing::TYPE_DOOR || t.type == Thing::TYPE_ARCH) && tx == fx && ty == fy) {
                // ANVIL.EXE 0x65220: tileset-specific door SFX (+ 284)
                static constexpr uint8_t DOOR_SFX[24] = {10,12,12,13,9,43,13,10,13,10,10,9,13,9,12,9,10,10,9,9,9,9,9,10};
                t.state = (t.state == 0) ? 1 : 0;
                logMessage(loc_.tr(t.state ? "log.door_opened" : "log.door_closed_act"));
                playSfx(static_cast<uint16_t>(284 + DOOR_SFX[level_.tilesetId % 24]));
                return;
            }
            if (t.type == Thing::TYPE_SWITCH && tx == fx && ty == fy) {
                // ANVIL.EXE 0x65209: tileset-specific switch SFX (+ 284)
                static constexpr uint8_t SWITCH_SFX[24] = {19,1,19,2,19,19,19,18,1,19,1,19,1,1,19,19,19,1,18,19,19,19,19,10};
                if (!(t.flags & 0x01)) {
                    triggerVm_.playHeroMonologue(1);
                    return;
                }
                if (t.state == 0) {
                    t.state = 1;
                    t.resId++;
                    logMessage(loc_.tr("log.switch"));
                    playSfx(static_cast<uint16_t>(284 + SWITCH_SFX[level_.tilesetId % 24]));
                    triggerVm_.execTrigger((t.param >> 8) & 0xFF);
                } else {
                    t.state = 0;
                    t.resId--;
                    logMessage(loc_.tr("log.switch"));
                    playSfx(static_cast<uint16_t>(284 + SWITCH_SFX[level_.tilesetId % 24]));
                    triggerVm_.execTrigger(t.param & 0xFF);
                }
                return;
            }
            if (t.type == Thing::TYPE_KEYHOLE && tx == fx && ty == fy) {
                if (t.flags & 0x01) {
                    uint16_t reqKey = t.param;
                    if (scriptHost_.hasOrTakeItem(reqKey, true)) {
                        logMessage("Used " + itemName(reqKey) + " in keyhole.");
                        playSfx(318); // ANVIL.EXE 0x20fec: RES.009[0x13e] unlock SFX
                        triggerVm_.execTrigger(static_cast<int>(t.aux));
                    } else {
                        logMessage("Needs key: " + itemName(reqKey));
                        triggerVm_.playHeroMonologue(5);
                    }
                    return;
                }
            }
            if (t.type == Thing::TYPE_NPC && tx == fx && ty == fy) {
                // Exact ANVIL.EXE 0x1e144: NPC monsterType = resId_index - 0x32 -> encounterId
                int npcId = (t.param < level_.monsters.size()) ? static_cast<int>(level_.monsters[t.param].monsterType) : static_cast<int>(t.param);
                int encId = std::clamp<int>(npcId, 0, std::max(0, static_cast<int>(anvilDat_.encounters.size()) - 1));
                dialogueQueue_.clear();
                dialogueNpcText_.clear();
                dialoguePlayerText_.clear();
                dialogueSlidingTopic_.clear();
                dialogueSpeaking_ = false;
                dialoguePendingExit_ = false;
                if (encId >= 0 && encounterVm_.startEncounter(encId)) {
                    mode_ = GameMode::Dialogue;
                    return;
                }
            }
            if (t.type == Thing::TYPE_DOOR && (t.w1 != 0 || t.w2 != 0) && tx == fx && ty == fy) {
                useStairs(t);
                return;
            }
            if (t.type == Thing::TYPE_STAIRS && tx == fx && ty == fy) {
                if (!useDungeonExit(t)) useStairs(t);
                return;
            }
            if (t.type == Thing::TYPE_PROP && tx == fx && ty == fy) {
                if (useWarpPortal(t)) return;
                // Exact ANVIL.EXE 0x21a2c Elemental Shrine (RES.003[0x96] = 0x6D + 0x29): accepts offering item 0x1D..0x2B
                if (t.resId == makeResId(3, 0x96)) {
                    if (t.param & 0x0100u) {
                        logMessage("The shrine has already been activated.");
                        return;
                    }
                    int reqItem = static_cast<int>(t.param & 0xFFu) - 6 + 0x1D;
                    if (reqItem >= 0x1D && reqItem <= 0x2B && scriptHost_.hasOrTakeItem(static_cast<uint16_t>(reqItem), true)) {
                        t.param |= 0x0100u;
                        playSfx(389); // ANVIL.EXE 0x21ad8: RES.009[0x185] shrine activation SFX
                        logMessage("Placed " + itemName(static_cast<uint16_t>(reqItem)) + " on the shrine.");
                    } else {
                        triggerVm_.playHeroMonologue(4);
                    }
                    return;
                }
                // Exact ANVIL.EXE 0x21810 Relic Pedestal & 0x1a70e..0x1a8b5 Mana/Healing Fountains (RES.003[0x9E] / [0x9F])
                if (t.resId == makeResId(3, 0x9E) || t.resId == makeResId(3, 0x9F)) {
                    uint16_t baseItem = (t.resId == makeResId(3, 0x9E)) ? 0xA9 : 0xAB;
                    for (uint16_t cand = baseItem; cand <= baseItem + 1; ++cand) {
                        if (scriptHost_.hasOrTakeItem(cand, true)) {
                            t.frame = static_cast<uint8_t>((cand - baseItem) + 1);
                            playSfx(308); // ANVIL.EXE 0x218d5: RES.009[0x134]
                            logMessage("Placed " + itemName(cand) + " on the pedestal.");
                            return;
                        }
                    }
                    // Drink from Mana Fountain (0x9E) or Healing Fountain (0x9F) (ANVIL.EXE 0x1a70e..0x1a8b5)
                    if (t.state == 0) {
                        bool isMana = (t.resId == makeResId(3, 0x9E));
                        t.state = 2; // full restore animation sequence
                        t.frame = isMana ? 11 : 1;
                        playSfx(389);
                        logMessage(isMana ? "You drink from the mana fountain." : "You drink from the healing fountain.");
                        return;
                    }
                }
            }
            if (t.type == Thing::TYPE_CONTAINER && tx == fx && ty == fy) {
                if (t.state == 0) {
                    t.state = 1;
                    uint16_t loot = static_cast<uint16_t>(1 + (t.param % 20));
                    player_.inventory.push_back(loot);
                    logMessage(loc_.fmt("log.chest_loot", {itemName(loot)}));
                    playSfx(308); // ANVIL.EXE 0x218d5: RES.009[0x134] chest open SFX
                } else {
                    logMessage(loc_.tr("log.chest_empty"));
                }
                return;
            }
            cur = nxt;
        }
    }
    logMessage(loc_.tr("log.nothing_happens"));
}

void Game::dropMonsterLoot(MonsterInstance& m, int x, int y) {
    for (uint16_t itemId : m.lootItems) {
        int idx = level_.allocThing();
        if (idx >= 0) {
            level_.things[idx].type = Thing::TYPE_ITEM;
            level_.things[idx].param = itemId;
            level_.things[idx].flags = 0x03;
            level_.things[idx].weight = (itemId < 250) ? RpgTables::ITEM_WEIGHT[itemId] : 1;
            level_.things[idx].resId = makeResId(6, static_cast<uint16_t>(0x011D + itemId));
            level_.linkThing(idx, x, y);
        }
    }
    m.lootItems.clear();
}

void Game::damageMonster(int monsterIdx, int dmg, const std::string& hitMsgPrefix) {
    if (monsterIdx < 0 || static_cast<size_t>(monsterIdx) >= level_.monsters.size()) return;
    auto& m = level_.monsters[monsterIdx];
    if (!m.active || m.isNpc || m.thingIdx >= DungeonLevel::MAX_THINGS) return;
    auto& t = level_.things[m.thingIdx];
    if (t.state != 0) return;

    m.hp -= dmg;
    if (m.hp <= 0) {
        m.hp = 0;
        m.animState = 1;      // Exact ANVIL.EXE AnimScript state 1 = Death
        m.animStep = 0;
        m.animTimerMs = 0;
        t.state = 2;          // Non-blocking dying state (still rendered until death anim finishes!)
        t.flags &= ~0x02u;    // Exact ANVIL.EXE 0x208d1: clear solid/blocking flag immediately on death!
        dropMonsterLoot(m, t.x, t.y); // Exact ANVIL.EXE 0x18cd2..0x18d19: drop loot immediately on lethal hit
        // Exact ANVIL.EXE 0x1c458..0x1c490: boss death variable triggers
        if (t.resId == makeResId(3, 0x4A) && anvilDat_.vars.size() > 0x4E) {
            anvilDat_.vars[0x4E] = 1;
        }
        if (hitMsgPrefix.empty()) logMessage(loc_.fmt("log.hit_slain", {std::to_string(dmg)}));
        else logMessage(loc_.fmt("log.spell_slain", {hitMsgPrefix, std::to_string(dmg)}));
        playSfx(static_cast<uint16_t>(3 + (m.monsterType % 46) * 6 + 4)); // monster death SFX
    } else {
        m.animState = 2; // Exact ANVIL.EXE AnimScript state 2 = Hurt flinch
        m.animStep = 0;
        m.animTimerMs = 0;
        m.lastAttackMs = sysGetTicksMs(); // Brief stagger on hit
        if (hitMsgPrefix.empty()) logMessage(loc_.fmt("log.hit_remain", {std::to_string(dmg), std::to_string(m.hp)}));
        else logMessage(loc_.fmt("log.spell_hit", {hitMsgPrefix, std::to_string(dmg), std::to_string(m.hp)}));
        playSfx(static_cast<uint16_t>(3 + (m.monsterType % 46) * 6 + 3)); // monster hurt SFX
    }
}

void Game::meleeAttack() {
    if (swingActive_) return; // Respect weapon swing cooldown (ANVIL.EXE 0x33ec0)

    // Crossbow (0x0C) consumes 1 Crossbow Bolt (0x1C) per shot
    if (player_.equippedWeapon == 0x0C) {
        if (!scriptHost_.hasOrTakeItem(0x1C, true)) {
            logMessage("Out of crossbow bolts!");
            playSfx(1);
            return;
        }
    }

    // Select exact ANVIL.EXE 0x69508 first-person weapon swing animation from RES.006[10..33]
    int wIdx = -1;
    if (player_.equippedWeapon >= 0x08 && player_.equippedWeapon <= 0x1B) wIdx = player_.equippedWeapon - 0x08;
    else if (player_.equippedWeapon == 0xC2) wIdx = 20;

    uint16_t animIdx = 31; // Unarmed fist swing (RES.006[31])
    if (wIdx >= 0 && wIdx < 21) {
        const auto& sa = RpgTables::WEAPON_SWING_ANIM[wIdx];
        int cnt = std::max<int>(1, sa.count);
        animIdx = static_cast<uint16_t>(10 + sa.base + (std::rand() % cnt));
    }
    swingResId_ = makeResId(6, animIdx);
    swingNumFrames_ = 5;
    if (const D3GR* gr = renderer_.getD3GR(swingResId_)) {
        if (gr->numFrames() > 0) swingNumFrames_ = gr->numFrames();
    }
    swingActive_ = true;
    swingImpactDone_ = false;
    swingFrame_ = 0;
    swingTimerMs_ = 0;
    attackFlashMs_ = 280;
    // Exact ANVIL.EXE 0x33d34..0x33d59: weapon swing adds exertion based on weapon weight
    int wWt = (player_.equippedWeapon >= 0 && player_.equippedWeapon < 250)
                  ? RpgTables::ITEM_WEIGHT[player_.equippedWeapon] : 4;
    exertionPoints_ = std::min(5000, exertionPoints_ + wWt + 8);
    exertionDecayMs_ = 5000;
    playSfx(398); // ANVIL.EXE 0x1f672: RES.009[0x18e] melee swing SFX
}

void Game::resolveMeleeHit() {
    int wIdx = -1;
    if (player_.equippedWeapon >= 0x08 && player_.equippedWeapon <= 0x1B) wIdx = player_.equippedWeapon - 0x08;
    else if (player_.equippedWeapon == 0xC2) wIdx = 20;
    int skillIdx = (wIdx >= 0 && wIdx < 21) ? RpgTables::WEAPON_SKILL[wIdx] : 0;
    int maxRange = (skillIdx == 1) ? 4 : 1; // Ranged weapons hit up to 4 cells ahead

    // Spell-casting legendary weapons (ANVIL.EXE RES.000[0x03F8 + id]):
    // 0x10 Staff of Lightning Wild -> Roaring Column (18), 0x19 SkullScreamer -> Laughing Skull (16),
    // 0x1A Inferno / 0x1B SoulWrought -> Unholy Conflagration (9)
    if (player_.equippedWeapon == 0x10) {
        castSpellById(18, player_.x, player_.y, player_.dir, false);
    } else if (player_.equippedWeapon == 0x19 && (std::rand() % 100) < 35) {
        castSpellById(16, player_.x, player_.y, player_.dir, false);
    } else if ((player_.equippedWeapon == 0x1A || player_.equippedWeapon == 0x1B) && (std::rand() % 100) < 40) {
        castSpellById(9, player_.x, player_.y, player_.dir, false);
    }

    for (int dist = 1; dist <= maxRange; ++dist) {
        int fx = (player_.x + DIR_DX[player_.dir] * dist) & 63;
        int fy = (player_.y + DIR_DY[player_.dir] * dist) & 63;
        uint8_t c = level_.cell(fx, fy);
        if (c != 0xFF && c != 0x02) break; // Blocked by wall

        bool blocked = false;
        uint16_t cur = level_.headAt(fx, fy);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            auto& t = level_.things[cur];
            if ((t.type == Thing::TYPE_ARCH && t.state == 0) ||
                (t.type == Thing::TYPE_DOOR && t.w1 == 0 && t.w2 == 0 && t.state == 0) ||
                (t.type == Thing::TYPE_SECRET_W1 && !(t.flags & 0x01))) {
                blocked = true;
            }
            if (t.type == Thing::TYPE_MONSTER && t.state == 0 && t.param < level_.monsters.size()) {
                // Exact ANVIL.EXE 0x33f7c..0x34055 damage formula: WEAPON_DMG + (Strength+Agility)/2 + skill*2
                int minD = (wIdx >= 0) ? RpgTables::WEAPON_DMG[wIdx].minDmg : 3;
                int maxD = (wIdx >= 0) ? RpgTables::WEAPON_DMG[wIdx].maxDmg : 7;
                if (maxD < minD) maxD = minD + 4;
                int baseRoll = minD + (std::rand() % (maxD - minD + 1));
                int statBonus = (effectiveStrength() + effectiveAgility()) / 2;
                int dmg = std::max(2, baseRoll + statBonus + player_.weaponSkills[skillIdx] * 2);
                if (player_.rageBuffMs > 0) dmg = (dmg * 3) / 2;
                // Apply exact ANVIL.EXE obj2.bin @ 0x657fc weapon-type resistance multiplier (tenths)
                uint16_t mType = level_.monsters[t.param].monsterType;
                if (mType < 50) {
                    int mult = RpgTables::MONSTER_RESIST[mType].wpn[std::clamp(skillIdx, 0, 3)];
                    dmg = (mult == 0) ? 0 : std::max(1, (dmg * mult) / 10);
                }

                player_.weaponXp += dmg;
                if (player_.weaponXp >= player_.weaponLevel * 50) {
                    player_.weaponLevel++;
                    player_.skillPoints += 2;
                    logMessage(loc_.fmt("log.wpn_level_up", {std::to_string(player_.weaponLevel)}));
                }
                damageMonster(static_cast<int>(t.param), dmg, "");
                return;
            }
            cur = t.next;
        }
        if (blocked) break;
    }
}

void Game::castSpellById(int spellId, int originX, int originY, int dir, bool isTrap) {
    if (spellId < 0 || spellId >= 28) return;
    int school = std::clamp<int>(RpgTables::SPELL_SCHOOL[spellId], 0, 6);
    int diceRoll = rollDice(RpgTables::SPELL_DICE[spellId]);
    int power = (diceRoll > 0 ? diceRoll : 12) + RpgTables::SPELL_POWER[spellId] / 4 + player_.magicSchools[school] * 3;

    if (!isTrap) {
        uint16_t sfx = RpgTables::SPELL_CAST_SFX[spellId];
        playSfx(static_cast<uint16_t>(284 + (sfx > 0 ? sfx : 130))); // ANVIL.EXE 0x31282: 284 + SPELL_SFX
    }

    // Authentic ANVIL.EXE utility, buff, heal, and hold spells (RES.000[0x024B..0x0266])
    if (!isTrap) {
        uint32_t buffDur = static_cast<uint32_t>(45000 + player_.magicSchools[school] * 8000);
        if (spellId == 1) { // Granite Ward of Tempered Skin
            player_.graniteWardMs = buffDur;
            logMessage("Granite Ward hardens your skin (+6 AC).");
            return;
        } else if (spellId == 5) { // Shrouded Gale of Vengeful Winds (knockback + wind damage)
            int fx = (originX + DIR_DX[dir & 3]) & 63;
            int fy = (originY + DIR_DY[dir & 3]) & 63;
            int bx = (fx + DIR_DX[dir & 3]) & 63;
            int by = (fy + DIR_DY[dir & 3]) & 63;
            bool pushed = false;
            uint16_t cur = level_.headAt(fx, fy);
            while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
                auto& t = level_.things[cur];
                uint16_t nxt = t.next;
                if (t.type == Thing::TYPE_MONSTER && t.state == 0 && t.param < level_.monsters.size()) {
                    if (level_.isWalkable(bx, by) && !(bx == player_.x && by == player_.y)) {
                        level_.moveThing(cur, bx, by);
                        pushed = true;
                    }
                    damageMonster(static_cast<int>(t.param), std::max(6, power / 2), "Shrouded Gale");
                    break;
                }
                cur = nxt;
            }
            if (pushed) logMessage("Shrouded Gale blasts your foe backward!");
            return;
        } else if (spellId == 19) { // Heavenly Mend of Unseen Artisans (ANVIL.EXE 0x31729: causeway.dfa + rubble clearing)
            if (mode_ == GameMode::Outside && player_.outsideNode == 4 &&
                anvilDat_.vars.size() > 0x12 && anvilDat_.vars[0x0b] != 5) {
                anvilDat_.vars[0x0b] = 5;
                anvilDat_.vars[0x10] = 0x10;
                anvilDat_.vars[0x11] = 0x11;
                anvilDat_.vars[0x12] = 0x12;
                if (vfs_.exists("causeway.dfa")) {
                    playCutscene({"causeway.dfa"}, GameMode::Outside);
                }
                logMessage("The collapsed causeway rises whole once more!");
                return;
            }
            // In dungeons: clear collapsed rubble/barrier props directly ahead
            int fx = (originX + DIR_DX[dir & 3]) & 63;
            int fy = (originY + DIR_DY[dir & 3]) & 63;
            uint16_t cur = level_.headAt(fx, fy);
            bool mended = false;
            while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
                auto& t = level_.things[cur];
                uint16_t nxt = t.next;
                if (t.type == Thing::TYPE_SECRET_W1 && !(t.flags & 0x01)) {
                    t.flags |= 0x01u;
                    mended = true;
                }
                cur = nxt;
            }
            logMessage(mended ? "Heavenly Mend clears the blocked passage!" : "Heavenly Mend shimmers softly.");
            return;
        } else if (spellId == 25) { // Ritual of Unmaking (massive unmaking damage)
            power = 120 + player_.magicSchools[school] * 15;
        } else if (spellId == 11) { // Fire Haven
            player_.fireHavenMs = buffDur;
            logMessage("Fire Haven shields you from flames.");
            return;
        } else if (spellId == 12) { // Shackles of Ice (freezes monsters ahead for 8s)
            bool hitAny = false;
            for (int dist = 1; dist <= 3; ++dist) {
                int fx = (originX + DIR_DX[dir & 3] * dist) & 63;
                int fy = (originY + DIR_DY[dir & 3] * dist) & 63;
                uint16_t cur = level_.headAt(fx, fy);
                while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
                    auto& t = level_.things[cur];
                    if (t.type == Thing::TYPE_MONSTER && t.state == 0 && t.param < level_.monsters.size()) {
                        level_.monsters[t.param].frozenMs = 8000 + player_.magicSchools[school] * 1000;
                        hitAny = true;
                    }
                    cur = t.next;
                }
            }
            logMessage(hitAny ? "Shackles of Ice freeze your foe in place!" : "Shackles of Ice crackle harmlessly.");
            return;
        } else if (spellId == 13) { // Reflections of the Lake
            player_.reflectionsMs = buffDur;
            logMessage("Reflections of the Lake ward off magic.");
            return;
        } else if (spellId == 20 || spellId == 21) { // Blessed Weave / Heightened Flesh (Heal + Cure Poison)
            int heal = power + (spellId == 21 ? 25 : 10);
            player_.hp = std::min(player_.maxHp, player_.hp + heal);
            player_.poisoned = false;
            logMessage(loc_.fmt("log.heal", {std::to_string(heal)}));
            return;
        } else if (spellId == 23) { // Strength of Titans
            player_.strengthBuffMs = buffDur;
            logMessage("Strength of Titans surges through you (+4 Str)!");
            return;
        } else if (spellId == 24) { // Rage of Fallen Heroes
            player_.rageBuffMs = buffDur;
            logMessage("Rage of Fallen Heroes empowers your strikes!");
            return;
        } else if (spellId == 26) { // Dark Cloak of Shadow
            player_.shadowCloakMs = buffDur;
            logMessage("The Dark Cloak of Shadow conceals you.");
            return;
        } else if (spellId == 27) { // Soul Link
            player_.soulLinkMs = buffDur * 2;
            logMessage("Soul Link binds your spirit against death.");
            return;
        }
    }

    // Exact ANVIL.EXE 0x31199..0x3125f: spawn animated 3D spell projectile
    int bIdx = std::clamp(player_.selectedSpellBookIdx, 0, 23);
    std::string spName = spellName(bIdx);
    int tx = (originX + DIR_DX[dir & 3]) & 63;
    int ty = (originY + DIR_DY[dir & 3]) & 63;
    uint8_t c = level_.cell(tx, ty);
    if (c != 0xFF && c != 0x02) {
        if (!isTrap) logMessage(loc_.fmt("log.spell_empty", {spName}));
        return;
    }
    int tidx = level_.allocThing();
    if (tidx >= 0) {
        auto& pt = level_.things[tidx];
        pt.type = Thing::TYPE_PROP;
        pt.flags = 0x02;
        pt.frame = 0;
        pt.state = 0;
        int8_t projOff = RpgTables::SPELL_PROJ_OFFSET[spellId];
        if (projOff >= 0) {
            pt.resId = makeResId(3, static_cast<uint16_t>(0xF4 + projOff));
        } else {
            // Fallback to the spell's animated crystal orb / effect sprite in RES.005
            pt.resId = makeResId(5, RpgTables::SPELL_PREVIEW_RES005[bIdx]);
        }
        level_.linkThing(tidx, tx, ty);
        ActiveProjectile proj;
        proj.thingIdx = tidx;
        proj.x = tx; proj.y = ty; proj.dir = dir & 3;
        proj.power = power;
        proj.school = school;
        proj.stepsLeft = 4;
        proj.isTrap = isTrap;
        proj.accumMs = 0;
        proj.spellName = spName;
        projectiles_.push_back(std::move(proj));
    }
}

void Game::updateProjectiles(uint32_t dtMs) {
    for (auto it = projectiles_.begin(); it != projectiles_.end(); ) {
        it->accumMs += dtMs;
        if (it->thingIdx >= 0 && it->thingIdx < DungeonLevel::MAX_THINGS) {
            level_.things[it->thingIdx].frame = static_cast<uint8_t>((it->accumMs / 60) & 7);
        }
        bool remove = false;
        // Check impact on current cell
        if (it->isTrap && it->x == player_.x && it->y == player_.y) {
            scriptHost_.damagePlayer(std::max(4, it->power / 2));
            logMessage("A trap spell strikes you!");
            remove = true;
        } else if (!it->isTrap) {
            uint16_t cur = level_.headAt(it->x, it->y);
            while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
                auto& t = level_.things[cur];
                if (t.type == Thing::TYPE_MONSTER && t.state == 0 && t.param < level_.monsters.size()) {
                    int spDmg = it->power;
                    uint16_t mType = level_.monsters[t.param].monsterType;
                    if (mType < 50) {
                        int mult = RpgTables::MONSTER_RESIST[mType].magic[std::clamp(it->school, 0, 6)];
                        spDmg = (mult == 0) ? 0 : std::max(1, (spDmg * mult) / 10);
                    }
                    damageMonster(static_cast<int>(t.param), spDmg, it->spellName);
                    remove = true;
                    break;
                }
                cur = t.next;
            }
        }
        if (!remove && it->accumMs >= 110) {
            it->accumMs = 0;
            it->stepsLeft--;
            int nx = (it->x + DIR_DX[it->dir]) & 63;
            int ny = (it->y + DIR_DY[it->dir]) & 63;
            uint8_t nc = level_.cell(nx, ny);
            if (it->stepsLeft <= 0 || (nc != 0xFF && nc != 0x02)) {
                remove = true;
            } else {
                it->x = nx; it->y = ny;
                if (it->thingIdx >= 0 && it->thingIdx < DungeonLevel::MAX_THINGS) {
                    level_.moveThing(static_cast<uint16_t>(it->thingIdx), nx, ny);
                }
            }
        }
        if (remove) {
            if (it->thingIdx >= 0 && it->thingIdx < DungeonLevel::MAX_THINGS) {
                level_.unlinkThing(static_cast<uint16_t>(it->thingIdx));
                level_.things[it->thingIdx].type = Thing::TYPE_FREE;
            }
            it = projectiles_.erase(it);
        } else {
            ++it;
        }
    }
}

void Game::castSpell() {
    if (player_.selectedSpellBookIdx < 0 || player_.selectedSpellBookIdx >= 24 ||
        !player_.knownSpells[player_.selectedSpellBookIdx]) {
        player_.selectedSpellBookIdx = -1;
        for (int i = 0; i < 24; ++i) {
            if (player_.knownSpells[i]) { player_.selectedSpellBookIdx = i; break; }
        }
    }
    if (player_.selectedSpellBookIdx < 0) {
        logMessage("No spells learned yet.");
        return;
    }
    int bIdx = std::clamp(player_.selectedSpellBookIdx, 0, 23);
    int spellId = RpgTables::BOOK_TO_SPELL[bIdx];
    int cost = std::max(1, static_cast<int>(RpgTables::SPELL_SP_COST[spellId]));
    if (player_.sp < cost) {
        logMessage(loc_.tr("log.no_sp"));
        return;
    }
    player_.sp -= cost;
    player_.magicXp += cost;
    if (player_.magicXp >= player_.magicLevel * 50) {
        player_.magicLevel++;
        player_.skillPoints += 2;
        logMessage("Magic level gained! Press L to allocate skills.");
    }
    castSpellById(spellId, player_.x, player_.y, player_.dir, false);
}

void Game::cycleSpellbook(int delta) {
    int cur = (player_.selectedSpellBookIdx >= 0 && player_.selectedSpellBookIdx < 24) ? player_.selectedSpellBookIdx : 0;
    bool hasAny = false;
    for (int i = 0; i < 24; ++i) if (player_.knownSpells[i]) { hasAny = true; break; }
    for (int step = 1; step <= 24; ++step) {
        int cand = (cur + delta * step + 240) % 24;
        if (!hasAny || player_.knownSpells[cand]) {
            player_.selectedSpellBookIdx = cand;
            return;
        }
    }
}

void Game::returnHeldItemToBag() {
    if (heldItem_ >= 0) {
        player_.inventory.push_back(static_cast<uint16_t>(heldItem_));
        heldItem_ = -1;
    }
    invInfoText_.clear();
}

void Game::dropItemToFloor(uint16_t itemId) {
    int tidx = level_.allocThing();
    if (tidx >= 0) {
        auto& it = level_.things[tidx];
        it.type = Thing::TYPE_ITEM;
        it.param = itemId;
        it.flags = 0x03;
        it.weight = (itemId < 250) ? RpgTables::ITEM_WEIGHT[itemId] : 1;
        it.resId = makeResId(6, static_cast<uint16_t>(0x011D + itemId));
        level_.linkThing(tidx, player_.x, player_.y);
        triggerVm_.onCellEntered(player_.x, player_.y);
    }
    playSfx(2);
    invInfoText_ = "Dropped: " + itemName(itemId);
    logMessage(invInfoText_);
}

bool Game::useItemById(uint16_t id) {
    if (id <= 0x07) { // Armor
        int16_t prev = player_.equippedArmor;
        player_.equippedArmor = static_cast<int16_t>(id);
        if (prev >= 0) player_.inventory.push_back(static_cast<uint16_t>(prev));
        invInfoText_ = "Equipped: " + itemName(id);
        logMessage(invInfoText_);
        return true;
    } else if ((id >= 0x08 && id <= 0x1B) || id == 0xC2) { // Weapon
        int16_t prev = player_.equippedWeapon;
        player_.equippedWeapon = static_cast<int16_t>(id);
        if (prev >= 0) player_.inventory.push_back(static_cast<uint16_t>(prev));
        invInfoText_ = "Equipped: " + itemName(id);
        logMessage(invInfoText_);
        return true;
    } else if (id >= 0x97 && id <= 0xA1) { // Amulets (passive stat/protection/regen bonuses)
        int16_t prev = player_.equippedAmulet;
        player_.equippedAmulet = static_cast<int16_t>(id);
        if (prev >= 0) player_.inventory.push_back(static_cast<uint16_t>(prev));
        invInfoText_ = "Wore: " + itemName(id);
        logMessage(invInfoText_);
        return true;
    } else if (id >= 0x73 && id <= 0x78) { // Containers (Leather Sacks & Chests, ANVIL.EXE 0x24b3d)
        openContainerId_ = (openContainerId_ == static_cast<int16_t>(id)) ? -1 : static_cast<int16_t>(id);
        invInfoText_ = (openContainerId_ >= 0) ? ("Opened: " + itemName(id)) : "Closed container.";
        return false; // Keep container in inventory/cursor!
    } else if (id >= 0x44 && id <= 0x51) { // Illustrated Spell Scrolls (RES.000[0x023C..0x0249])
        uint8_t spId = RpgTables::SCROLL_TO_SPELL[id - 0x44];
        scriptHost_.learnSpell(spId);
        invInfoText_ = "Read: " + itemName(id);
        openScrollReader(id, mode_);
        return false; // Keep scroll readable in bag
    } else if (id >= 0x52 && id <= 0x6A) { // Lore Scrolls, Books & Parchments (RES.000[0x017A + id])
        invInfoText_ = "Read: " + itemName(id);
        openScrollReader(id, mode_);
        return false; // Never destroy lore/quest scrolls!
    } else if (id >= 0x8D && id <= 0x92) { // Spell Figurines & Cube of Magic Immersion
        static constexpr int FIG_SPELL[6] = {0, 16, 26, 18, -1, 27};
        int sp = FIG_SPELL[id - 0x8D];
        if (sp >= 0) {
            castSpellById(sp, player_.x, player_.y, player_.dir, false);
            invInfoText_ = "Activated: " + itemName(id);
        } else {
            player_.poisoned = false;
            invInfoText_ = "Dispelled afflictions.";
        }
        return false;
    } else if (id == 0xB1 || id == 0xC0) { // Rod/Staff of Unmaking -> Ritual of Unmaking
        castSpellById(25, player_.x, player_.y, player_.dir, false);
        invInfoText_ = "Activated: " + itemName(id);
        return false;
    } else if (id == 0xC1) { // Rod of Magic Immersion -> dispels all magic effects / poison
        player_.poisoned = false;
        invInfoText_ = "Dispelled all afflictions.";
        logMessage(invInfoText_);
        return false;
    } else if (id >= 0x1D && id <= 0x2B) { // Elemental Shrine offering gems used from hand (ANVIL.EXE 0x34752)
        int fx = (player_.x + DIR_DX[player_.dir]) & 63;
        int fy = (player_.y + DIR_DY[player_.dir]) & 63;
        uint16_t cur = level_.headAt(fx, fy);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            auto& t = level_.things[cur];
            if (t.type == Thing::TYPE_PROP && t.resId == makeResId(3, 0x96) && !(t.param & 0x0100u)) {
                t.param |= 0x0100u;
                playSfx(389);
                invInfoText_ = "Placed " + itemName(id) + " on the shrine.";
                logMessage(invInfoText_);
                return true;
            }
            cur = t.next;
        }
        invInfoText_ = "Face an Elemental Shrine to use " + itemName(id) + ".";
        return false;
    } else if (id == 0xD2) { // Special Level 5 (1,17) South quest trigger (ANVIL.EXE 0x358ce..0x35995)
        if (player_.levelId == 5 && player_.x == 1 && player_.y == 17 && player_.dir == 2) {
            if (anvilDat_.vars.size() > 0x7B) anvilDat_.vars[0x7B] = 1;
            playSfx(8);
            invInfoText_ = "The relic resonates with ancient power!";
            logMessage(invInfoText_);
            return true;
        }
        invInfoText_ = "Cannot use " + itemName(id) + " here.";
        return false;
    } else if (id == 0xD6) { // Whistle of Fiery Beckons (ANVIL.EXE 0x34897)
        playSfx(0x75);
        invInfoText_ = "The Whistle of Fiery Beckons rings out!";
        logMessage(invInfoText_);
        return false;
    } else if (id == 0xA9) { // Ivory Void Half -> regenerates 50d10 SP (ANVIL.EXE 0x34962)
        int gain = rollDice("50d10");
        player_.sp = std::min(player_.maxSp, player_.sp + gain);
        invInfoText_ = "Restored " + std::to_string(gain) + " SP!";
        logMessage(invInfoText_);
        return true;
    } else if (id == 0xAA) { // Jet Void Half -> regenerates all used SP (ANVIL.EXE 0x3491e)
        player_.sp = player_.maxSp;
        invInfoText_ = "Spell points fully restored!";
        logMessage(invInfoText_);
        return true;
    } else if (id == 0xAC) { // Symbol of Flesh - Gold -> regenerates all lost HP (ANVIL.EXE 0x3492a)
        player_.hp = player_.maxHp;
        player_.poisoned = false;
        invInfoText_ = "Health fully restored!";
        logMessage(invInfoText_);
        return true;
    } else if (id == 0xBC) { // Eye of Insight -> reveals entire floor automap (ANVIL.EXE 0x3487b)
        for (auto& fl : level_.mapFlags) fl |= 0x01;
        invInfoText_ = "Eye of Insight reveals the entire map!";
        logMessage(invInfoText_);
        return false;
    } else if (id == 0xBE) { // Hourglass of Temporal Freeze -> freezes all monsters on floor (ANVIL.EXE 0x348d1)
        for (auto& m : level_.monsters) {
            if (m.active && !m.isNpc) m.frozenMs = 15000;
        }
        invInfoText_ = "Time freezes around your foes!";
        logMessage(invInfoText_);
        return false;
    } else if (id == 0xB7 || id == 0xE8) { // Coffer (0xB7) + Dark Slag (0xE8) -> Coffer Containing the Dark Slag (0xBB)
        uint16_t other = (id == 0xB7) ? 0xE8 : 0xB7;
        if (scriptHost_.hasOrTakeItem(other, true)) {
            player_.inventory.push_back(0xBB);
            invInfoText_ = "Placed Dark Slag into the Coffer!";
            logMessage(invInfoText_);
            return true;
        }
        invInfoText_ = "Needs " + itemName(other) + ".";
        return false;
    } else if (id == 0xAE) { // Iron Titan Giant Shrink Puzzle (ANVIL.EXE 0x353f5..0x35530)
        if (player_.levelId >= 20 && player_.levelId <= 22 && player_.x == 14 && player_.y == 16 && anvilDat_.vars.size() > 0x59) {
            if (player_.levelId == 20) anvilDat_.vars[0x56] = 1;
            else if (player_.levelId == 21) { anvilDat_.vars[0x56] = 1; anvilDat_.vars[0x57] = 1; }
            else if (player_.levelId == 22) { anvilDat_.vars[0x56] = 1; anvilDat_.vars[0x57] = 1; anvilDat_.vars[0x58] = 1; }
            playSfx(307);
            invInfoText_ = "The giant shrinks before your eyes!";
            logMessage(invInfoText_);
            return false;
        }
        invInfoText_ = "Cannot use " + itemName(id) + " here.";
        return false;
    } else if (id == 0xD1) { // Enchanted Sea Conch (ANVIL.EXE 0x35870..0x358b6 -> Encounter 9)
        if ((player_.outsideNode == 7 && player_.outsideHeading == 0) ||
            (player_.outsideNode == 8 && player_.outsideHeading == 4)) {
            returnHeldItemToBag();
            if (encounterVm_.startEncounter(9)) {
                mode_ = GameMode::Dialogue;
            }
            return false;
        }
        invInfoText_ = "Face the open water to sound the conch.";
        return false;
    } else if (id == 0xD3) { // Horn of Summons (ANVIL.EXE 0x3599a..0x35a31 -> d10steed.dfa)
        if (player_.outsideNode == 0x46) {
            playSfx(0xD3);
            returnHeldItemToBag();
            pendingOutsideNode_ = 0x47;
            pendingOutsideHeading_ = 4;
            if (vfs_.exists("d10steed.dfa")) playCutscene({"d10steed.dfa"}, GameMode::Outside);
            else { player_.outsideNode = 0x47; player_.outsideHeading = 4; mode_ = GameMode::Outside; }
            return false;
        }
        invInfoText_ = "The horn echoes across the silent land.";
        return false;
    } else if (id == 0xE6) { // Trumpet of Earthen Quake (ANVIL.EXE 0x35a36..0x35b00 -> wtrwhl01.dfa)
        if (player_.outsideNode == 0x10) {
            playSfx(0x76);
            returnHeldItemToBag();
            if (anvilDat_.vars.size() > 0x18) {
                anvilDat_.vars[0x16] = 0x0E;
                anvilDat_.vars[0x18] = 0x10;
            }
            pendingOutsideNode_ = 0x0E;
            pendingOutsideHeading_ = 0;
            if (vfs_.exists("wtrwhl01.dfa")) playCutscene({"wtrwhl01.dfa"}, GameMode::Outside);
            else { player_.outsideNode = 0x0E; player_.outsideHeading = 0; mode_ = GameMode::Outside; }
            return false;
        }
        invInfoText_ = "The trumpet rumbles softly.";
        return false;
    } else if (id >= 0x7B && id <= 0x8C) { // Potions & Elixirs
        std::string nm = itemName(id);
        if (nm.find("Strength") != std::string::npos) {
            player_.strengthBuffMs = 60000;
            invInfoText_ = "Drank " + nm + " (+4 Strength)";
        } else if (nm.find("Stamina") != std::string::npos) {
            player_.staminaBuffMs = 60000;
            invInfoText_ = "Drank " + nm + " (+4 Stamina)";
        } else if (nm.find("Agility") != std::string::npos) {
            player_.agilityBuffMs = 60000;
            invInfoText_ = "Drank " + nm + " (+4 Agility)";
        } else if (nm.find("Fire") != std::string::npos) {
            player_.fireHavenMs = 60000;
            invInfoText_ = "Drank " + nm + " (Fire Resist)";
        } else {
            player_.hp = std::min(player_.maxHp, player_.hp + 35);
            player_.sp = std::min(player_.maxSp, player_.sp + 25);
            player_.poisoned = false;
            invInfoText_ = "Drank " + nm + " (+35 HP, +25 SP)";
        }
        logMessage(invInfoText_);
        return true;
    } else {
        // Keys, quest items, rings, lanterns: NEVER destroy on Use!
        invInfoText_ = "Cannot use " + itemName(id) + " here.";
        logMessage(invInfoText_);
        return false;
    }
}

void Game::useInventoryItem(size_t invIdx) {
    if (invIdx >= player_.inventory.size()) return;
    uint16_t id = player_.inventory[invIdx];
    player_.inventory.erase(player_.inventory.begin() + static_cast<ptrdiff_t>(invIdx));
    if (!useItemById(id)) {
        player_.inventory.insert(player_.inventory.begin() + static_cast<ptrdiff_t>(invIdx), id);
    }
}

void Game::travelOutside() {
    if (player_.outsideNode < 0 || static_cast<size_t>(player_.outsideNode) >= anvilDat_.outside.size()) return;
    const auto& node = anvilDat_.outside[player_.outsideNode];
    int cur = player_.outsideNode;
    int hdg = player_.outsideHeading & 15;
    int16_t dest = anvilDat_.resolveVal(node.headings[hdg].destNode);

    if (dest == 0 || dest == 0xFE) return;

    // Exact ANVIL.EXE 0x2e863 -> 0x2e334: Victory Ending Sequence!
    // Checks item 0xBB (Coffer Containing the Dark Slag) and item 0xDB (Hallowed Wreath of Elder Leaves)
    if (dest == 0x63) {
        bool hasCoffer = hasItemAnywhere(0xBB);
        bool hasWreath = hasItemAnywhere(0xDB);
        std::vector<std::string> endingDfas;
        if (vfs_.exists("864zz.dfa")) endingDfas.push_back("864zz.dfa");
        if (hasCoffer && hasWreath) {
            if (vfs_.exists("win1.dfa"))  endingDfas.push_back("win1.dfa");
            if (vfs_.exists("win3a.dfa")) endingDfas.push_back("win3a.dfa");
            if (vfs_.exists("win3b.dfa")) endingDfas.push_back("win3b.dfa");
        } else if (hasCoffer) {
            if (vfs_.exists("win1.dfa"))  endingDfas.push_back("win1.dfa");
            if (vfs_.exists("win2.dfa"))  endingDfas.push_back("win2.dfa");
        }
        if (!endingDfas.empty()) {
            playCutscene(endingDfas, GameMode::TitleMenu);
        } else {
            mode_ = GameMode::TitleMenu;
        }
        return;
    }

    char dfaBuf[32];
    // Dungeon entry: %02d%1Xzz.DFA (0x2e630)
    if (dest == 0xFF || dest == 0x11) {
        std::snprintf(dfaBuf, sizeof(dfaBuf), "%02d%1Xzz.DFA", cur, hdg);
        pendingDungeonLvl_ = node.enterLevel;
        pendingDungeonX_ = node.enterX;
        pendingDungeonY_ = node.enterY;
        pendingDungeonDir_ = node.enterFacing;
        if (vfs_.exists(dfaBuf)) {
            playCutscene({dfaBuf}, GameMode::Dungeon);
        } else {
            pendingDungeonLvl_ = -1;
            enterLevel(node.enterLevel, node.enterX, node.enterY, node.enterFacing);
        }
        return;
    }

    if (dest > 0 && static_cast<size_t>(dest) < anvilDat_.outside.size()) {
        // Default overworld travel DFA: %02d%1X%02d.DFA (with %02d%1X%02dx.DFA overrides from 0x2e8a3)
        bool useAltX = false;
        if ((cur == 53 && hdg == 0xC && player_.heroIndex == 2) ||
            (cur == 54 && hdg == 0x0 && player_.heroIndex == 2) ||
            (cur == 55 && hdg == 0x8 && player_.heroIndex == 2)) {
            useAltX = true;
        }
        std::snprintf(dfaBuf, sizeof(dfaBuf), useAltX ? "%02d%1X%02dx.DFA" : "%02d%1X%02d.DFA", cur, hdg, dest);
        pendingOutsideNode_ = dest;
        pendingOutsideHeading_ = -1;
        if (dest == 0x10) pendingOutsideHeading_ = 1;
        else if (dest == 0x43) pendingOutsideHeading_ = 8;
        else if (dest == 0x56) pendingOutsideHeading_ = 0;

        if (vfs_.exists(dfaBuf)) {
            playCutscene({dfaBuf}, GameMode::Outside);
        } else {
            player_.outsideNode = dest;
            if (pendingOutsideHeading_ >= 0) player_.outsideHeading = pendingOutsideHeading_;
            pendingOutsideNode_ = -1;
            pendingOutsideHeading_ = -1;
            // Exact ANVIL.EXE 0x2e4a0..0x2e5b5: Overworld node/heading auto-encounters & hero monologues
            int oKey = ((player_.outsideNode & 0xFF) << 4) | (player_.outsideHeading & 15);
            if (oKey == 0x28 && anvilDat_.vars.size() > 0x32 && anvilDat_.vars[0x32] == 0) {
                if (encounterVm_.startEncounter(6)) mode_ = GameMode::Dialogue;
            } else if (oKey == 0x12D) {
                if (encounterVm_.startEncounter(20)) mode_ = GameMode::Dialogue;
            } else if (oKey == 0x44) {
                triggerVm_.playHeroMonologue(12);
            } else if (oKey == 0x70) {
                triggerVm_.playHeroMonologue(11);
            } else if (oKey == 0xD0) {
                triggerVm_.playHeroMonologue(9);
            } else if (oKey == 0x101) {
                triggerVm_.playHeroMonologue(8);
            } else if (oKey == 0x348) {
                triggerVm_.playHeroMonologue(15);
            }
        }
    }
}

void Game::initLevelNpcs() {
    // Exact ANVIL.EXE 0x1dd5b..0x1dddd: initialize every NPC's AnimScript state 0 frame & initial overlay
    for (auto& m : level_.monsters) {
        if (!m.active || !m.isNpc || m.thingIdx >= DungeonLevel::MAX_THINGS) continue;
        auto& t = level_.things[m.thingIdx];
        uint16_t npcIdx = m.monsterType;
        uint16_t scriptIdx = static_cast<uint16_t>(52 + npcIdx);
        auto it = animScripts_.find(scriptIdx);
        if (it == animScripts_.end()) {
            AnimScript as;
            as.load(res_, scriptIdx);
            it = animScripts_.emplace(scriptIdx, std::move(as)).first;
        }
        const auto& as = it->second;
        if (!as.rawBytecode.empty()) {
            m.animPos = as.stateOffsets[0];
            if (m.animPos < as.rawBytecode.size()) {
                int8_t v = as.rawBytecode[m.animPos];
                if (v >= 0) {
                    bool flip = (v >= 100);
                    t.frame = static_cast<uint8_t>(flip ? (v - 100) : v);
                    t.flags = (t.flags & ~0x04u) | (flip ? 0x04u : 0u);
                }
            }
        }
        m.overlayResId = t.resId;
        m.overlayFrame = (npcIdx < 52) ? RpgTables::NPC_ANIM_INFO[npcIdx].initOverlay : 0;
    }
}

void Game::updateNpcs(uint32_t nowMs) {
    static uint32_t lastNpcTickMs = 0;
    if (lastNpcTickMs != 0 && nowMs >= lastNpcTickMs && (nowMs - lastNpcTickMs) < 160) return;
    lastNpcTickMs = nowMs;

    int talkX = (player_.x + DIR_DX[player_.dir]) & 63;
    int talkY = (player_.y + DIR_DY[player_.dir]) & 63;

    for (auto& m : level_.monsters) {
        if (!m.active || !m.isNpc || m.thingIdx >= DungeonLevel::MAX_THINGS) continue;
        auto& t = level_.things[m.thingIdx];
        uint16_t npcIdx = m.monsterType;
        const auto* info = (npcIdx < 52) ? &RpgTables::NPC_ANIM_INFO[npcIdx] : nullptr;

        bool speaking = (mode_ == GameMode::Dialogue && dialogueSpeaking_ && !dialogueCurrentIsPlayer_ &&
                         t.x == talkX && t.y == talkY);

        if (!speaking && info && t.resId != makeResId(3, 0x3A) && t.resId != makeResId(3, 0x5A)) {
            if (t.resId == makeResId(3, 0x41) || t.resId == makeResId(3, 0x43)) {
                // Exact ANVIL.EXE 0x1ffe8..0x20019: conditional overlay from vars[0x7A]
                m.overlayFrame = (anvilDat_.vars.size() > 0x7A && anvilDat_.vars[0x7A] > 0)
                                     ? static_cast<uint8_t>(anvilDat_.vars[0x7A])
                                     : 0;
            } else {
                m.overlayFrame = info->initOverlay;
            }
        }

        // Exact ANVIL.EXE 0x1c430..0x1c495: NPC 24 (RES.003[0x4A]) vars[0x4E] trigger state machine
        if (t.resId == makeResId(3, 0x4A) && anvilDat_.vars.size() > 0x4E) {
            if (t.frame > 7 && t.frame < 17) {
                if (t.frame >= 13) anvilDat_.vars[0x4E] = 1;
                continue;
            }
            if (t.frame == 17) {
                t.frame = 18;
                anvilDat_.vars[0x4E] = 2;
                uint16_t sIdx4A = static_cast<uint16_t>(52 + npcIdx);
                auto it4A = animScripts_.find(sIdx4A);
                if (it4A != animScripts_.end()) m.animPos = it4A->second.stateOffsets[3];
            }
        }

        // Exact ANVIL.EXE 0x1c495..0x1c5cd: advance NPC AnimScript bytecode
        uint16_t scriptIdx = static_cast<uint16_t>(52 + npcIdx);
        auto it = animScripts_.find(scriptIdx);
        if (it == animScripts_.end()) {
            AnimScript as;
            as.load(res_, scriptIdx);
            it = animScripts_.emplace(scriptIdx, std::move(as)).first;
        }
        const auto& as = it->second;
        bool runBody = !(speaking && info && !(info->flags & 0x02));
        if (runBody && !as.rawBytecode.empty()) {
            m.animPos++;
            if (m.animPos >= as.rawBytecode.size()) m.animPos = as.stateOffsets[0];
            if (as.rawBytecode[m.animPos] == static_cast<int8_t>(0xA6)) {
                m.animPos++;
                if (m.animPos >= as.rawBytecode.size()) m.animPos = as.stateOffsets[0];
            }
            if (as.rawBytecode[m.animPos] == static_cast<int8_t>(0xAB)) {
                if (m.animPos + 1 < as.rawBytecode.size()) {
                    int sfxOff = static_cast<uint8_t>(as.rawBytecode[m.animPos + 1]);
                    playSfxAt(static_cast<uint16_t>(0x011C + sfxOff), t.x, t.y);
                }
                m.animPos += 2;
                if (m.animPos >= as.rawBytecode.size()) m.animPos = as.stateOffsets[0];
            }
            if (as.rawBytecode[m.animPos] == static_cast<int8_t>(0x9E)) {
                uint8_t nextSt = (m.animPos + 1 < as.rawBytecode.size())
                                     ? static_cast<uint8_t>(as.rawBytecode[m.animPos + 1])
                                     : 0;
                m.animPos = (nextSt < 10) ? as.stateOffsets[nextSt] : as.stateOffsets[0];
            }
            if (m.animPos >= as.rawBytecode.size() || as.rawBytecode[m.animPos] == static_cast<int8_t>(0x9D)) {
                m.animPos = as.stateOffsets[0];
            }
            int8_t v = as.rawBytecode[m.animPos];
            if (v >= 0) {
                bool flip = (v >= 100);
                t.frame = static_cast<uint8_t>(flip ? (v - 100) : v);
                t.flags = (t.flags & ~0x04u) | (flip ? 0x04u : 0u);
            }
            // Exact ANVIL.EXE 0x1c5a8..0x1c5cd: NPC 8 (RES.003[0x3A]) split-layer body/overlay
            if (t.resId == makeResId(3, 0x3A)) {
                if (t.frame >= 21) {
                    m.overlayResId = t.resId;
                    m.overlayFrame = t.frame;
                    t.frame = 6;
                } else {
                    m.overlayFrame = 0;
                }
            }
            // Exact ANVIL.EXE 0x1c5d2..0x1c639: NPC 22 (RES.003[0x48]) despawns at frame 0x1C
            if (t.resId == makeResId(3, 0x48) && t.frame == 0x1C) {
                level_.unlinkThing(m.thingIdx);
                t.type = Thing::TYPE_FREE;
                m.active = false;
                continue;
            }
            // Exact ANVIL.EXE 0x1c63e..0x1c6ac: NPC 40 (RES.003[0x5A]) idle blink overlay (19..28)
            if (t.resId == makeResId(3, 0x5A) && !speaking) {
                if (m.overlayFrame == 0) {
                    if (t.frame == 0 && (std::rand() % 10) < 2) {
                        m.overlayResId = t.resId;
                        m.overlayFrame = 19;
                    }
                } else if (m.overlayFrame >= 19) {
                    uint8_t nf = static_cast<uint8_t>(t.frame + 19);
                    m.overlayFrame = (nf == 29) ? 0 : nf;
                }
            }
        }

        // Exact ANVIL.EXE 0x1c6ac..0x1c78d: talking mouth overlay animation
        if (speaking && info && info->talkCount > 0) {
            if (t.resId == makeResId(3, 0x5A)) {
                // Exact ANVIL.EXE 0x1c6c3..0x1c6ed & obj2.bin @ 0x651b8
                static constexpr uint8_t NPC40_OV[11] = {11, 12, 13, 0, 14, 0, 15, 16, 17, 9, 18};
                if (t.frame < 11) {
                    m.overlayResId = t.resId;
                    m.overlayFrame = NPC40_OV[t.frame];
                }
            } else if (info->flags & 0x02) {
                uint8_t nf = static_cast<uint8_t>(info->talkStart + (std::rand() % info->talkCount));
                if (info->talkCount > 1 && nf == m.overlayFrame) {
                    nf = static_cast<uint8_t>(info->talkStart + ((nf - info->talkStart + 1) % info->talkCount));
                }
                m.overlayResId = t.resId;
                m.overlayFrame = nf;
            } else if (info->flags & 0x04) {
                if (t.frame < info->talkStart || t.frame + 1 >= info->talkStart + info->talkCount) {
                    t.frame = info->talkStart;
                } else {
                    t.frame++;
                }
            }
        }
    }
}

void Game::updateMonsters(uint32_t nowMs) {
    static uint32_t prevMs = 0;
    uint32_t dtMs = (prevMs == 0 || nowMs < prevMs) ? 16 : std::min<uint32_t>(100, nowMs - prevMs);
    prevMs = nowMs;
    int animTick = static_cast<int>(nowMs / 220);

    auto hasClosedBarrier = [&](int cx, int cy) -> bool {
        uint16_t cur = level_.headAt(cx, cy);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            const auto& bt = level_.things[cur];
            if ((bt.type == Thing::TYPE_ARCH && bt.state == 0) ||
                (bt.type == Thing::TYPE_DOOR && bt.w1 == 0 && bt.w2 == 0 && bt.state == 0) ||
                (bt.type == Thing::TYPE_SECRET_W1 && !(bt.flags & 0x01))) {
                return true;
            }
            cur = bt.next;
        }
        return false;
    };

    for (auto& m : level_.monsters) {
        if (!m.active || m.isNpc || m.thingIdx >= DungeonLevel::MAX_THINGS) continue;
        auto& t = level_.things[m.thingIdx];
        if (t.state == 1) continue;

        uint16_t scriptIdx = static_cast<uint16_t>(2 + (m.monsterType % 98));
        auto it = animScripts_.find(scriptIdx);
        if (it == animScripts_.end()) {
            AnimScript as;
            as.load(res_, scriptIdx);
            it = animScripts_.emplace(scriptIdx, std::move(as)).first;
        }

        auto applyAnim = [&](int stIdx, int step, bool* outHit = nullptr) {
            bool flipH = false;
            int8_t sfxSlot = -2;
            uint8_t prevFrame = t.frame;
            t.frame = it->second.sampleFrame(stIdx, step, &flipH, outHit, &sfxSlot);
            if (flipH) t.flags |= 0x04u;
            else t.flags &= ~0x04u;
            // Exact ANVIL.EXE 0x1a0e6..0x1a120 + 0x18734: play spatial monster SFX on frame transition
            if (t.frame != prevFrame && sfxSlot >= -1) {
                uint16_t sfxId = (sfxSlot == -1)
                    ? static_cast<uint16_t>(6 + (m.monsterType % 46) * 6)
                    : static_cast<uint16_t>(3 + (m.monsterType % 46) * 6 + sfxSlot);
                if (sfxSlot >= 0 || (std::rand() % 6) == 0) {
                    playSfxAt(sfxId, t.x, t.y);
                }
            }
        };

        // Dying animation sequence (Exact ANVIL.EXE AnimScript state 1 = Death)
        if (m.animState == 1 || t.state == 2) {
            m.animTimerMs += dtMs;
            if (m.animTimerMs >= 80) {
                m.animTimerMs = 0;
                m.animStep++;
                int deathLen = (it->second.states.size() > 1 && !it->second.states[1].empty())
                                   ? static_cast<int>(it->second.states[1].size())
                                   : 4;
                if (m.animStep >= deathLen) {
                    // Exact ANVIL.EXE 0x1bf8c: convert dead monster into TYPE_CORPSE (0x06), never blocks!
                    applyAnim(1, std::max(0, deathLen - 1));
                    dropMonsterLoot(m, t.x, t.y);
                    m.active = false;
                    t.type = Thing::TYPE_CORPSE;
                    t.state = 1;
                    t.flags &= ~0x02u;
                    continue;
                }
            }
            applyAnim(1, m.animStep);
            continue;
        }

        // Hurt flinch animation (Exact ANVIL.EXE AnimScript state 2 = Hurt)
        if (m.animState == 2) {
            m.animTimerMs += dtMs;
            applyAnim(2, static_cast<int>(m.animTimerMs / 90));
            if (m.animTimerMs >= 360) {
                m.animState = 3; // back to Idle
                m.animTimerMs = 0;
            }
            continue;
        }

        // Shackles of Ice freeze timer (ANVIL.EXE spell 12)
        if (m.frozenMs > 0) {
            m.frozenMs = (m.frozenMs > dtMs) ? (m.frozenMs - dtMs) : 0;
            applyAnim(3, 0);
            continue;
        }

        int dx = player_.x - t.x;
        int dy = player_.y - t.y;
        int dist = std::abs(dx) + std::abs(dy);
        bool barrier = hasClosedBarrier(t.x, t.y) || hasClosedBarrier(player_.x, player_.y);

        // Dark Cloak of Shadow (spell 26): monsters do not pursue or shoot unless directly adjacent
        if (player_.shadowCloakMs > 0 && dist > 1) {
            m.wasAdjacent = false;
            applyAnim(3, animTick);
            continue;
        }

        if (dist == 1 && !barrier) {
            if (!m.wasAdjacent) {
                // Wind-up delay so monsters never instant-hit on frame 0 when becoming adjacent
                m.wasAdjacent = true;
                m.lastAttackMs = nowMs;
            }
            bool hitFrame = false;
            applyAnim(0, animTick, &hitFrame); // Exact ANVIL.EXE AnimScript state 0 = Attack + 0x9E hit frame
            if ((hitFrame && nowMs - m.lastAttackMs >= 1200) || nowMs - m.lastAttackMs >= 1900) {
                m.lastAttackMs = nowMs;
                const auto& ms = RpgTables::MONSTER_STATS[m.monsterType < 50 ? m.monsterType : 0];
                int rawDmg = std::max<int>(1, ms.atkDmg + (ms.atkDice > 0 ? (std::rand() % (ms.atkDice + 1)) : 0));
                int armorAc = effectiveAC();
                int dodge = effectiveAgility() / 2;
                int dmg = std::max(1, rawDmg - armorAc - (dodge / 2));
                if (player_.equippedAmulet == 0x9F) dmg = std::max(1, (dmg * 3) / 4);
                player_.hp -= dmg;
                hurtFlashMs_ = 180;
                logMessage(loc_.fmt("log.monster_hit", {std::to_string(dmg)}));
                playSfx(static_cast<uint16_t>(3 + (m.monsterType % 46) * 6 + 2)); // monster attack
                // Venomous monsters can poison the player on hit
                if (!player_.poisoned && m.monsterType >= 10 && ms.atkDice >= 5 && (std::rand() % 100) < 15) {
                    player_.poisoned = true;
                    logMessage("You have been poisoned!");
                }
                if (player_.hp <= 0) {
                    if (player_.soulLinkMs > 0) {
                        player_.soulLinkMs = 0;
                        player_.hp = std::max(1, player_.maxHp / 3);
                        logMessage("Soul Link saves you from death!");
                        continue;
                    }
                    player_.hp = 0;
                    logMessage(loc_.tr("log.fallen"));
                    const char* failDfa = hasItemAnywhere(0xBB) ? "failendb.dfa" : "failenda.dfa";
                    if (vfs_.exists(failDfa)) playCutscene({failDfa}, GameMode::GameOver);
                    else mode_ = GameMode::GameOver;
                    return;
                }
            }
        } else {
            m.wasAdjacent = false;
            // Exact ANVIL.EXE 0x1f1c0..0x1f204: Monster Ranged Spell Attack (AnimScript state 5 + MONSTER_STATS.rangedSpell)
            const auto& msR = RpgTables::MONSTER_STATS[m.monsterType < 50 ? m.monsterType : 0];
            if (msR.rangedSpell >= 0 && msR.rangedChance > 0 && dist >= 2 && dist <= 5 && (dx == 0 || dy == 0) && !barrier) {
                int rDir = (dx > 0) ? 1 : (dx < 0) ? 3 : (dy > 0) ? 2 : 0;
                bool clearLos = true;
                for (int step = 1; step < dist; ++step) {
                    int lx = (t.x + DIR_DX[rDir] * step) & 63;
                    int ly = (t.y + DIR_DY[rDir] * step) & 63;
                    uint8_t c = level_.cell(lx, ly);
                    if (c == 0 || c == 1 || hasClosedBarrier(lx, ly)) { clearLos = false; break; }
                }
                if (clearLos && nowMs - m.lastAttackMs >= 2600 && (std::rand() % 100) < std::max<int>(msR.rangedChance, 15)) {
                    m.lastAttackMs = nowMs;
                    applyAnim(5, animTick); // State 5 = Ranged Attack
                    playSfxAt(static_cast<uint16_t>(3 + (m.monsterType % 46) * 6 + 3), t.x, t.y);
                    int spIdx = level_.allocThing();
                    if (spIdx >= 0) {
                        auto& pt = level_.things[spIdx];
                        pt.type = Thing::TYPE_PROP;
                        pt.resId = makeResId(3, static_cast<uint16_t>(0x00F4 + (msR.rangedSpell % 6)));
                        pt.flags = 0x03;
                        level_.linkThing(spIdx, t.x, t.y);
                        ActiveProjectile pr;
                        pr.thingIdx = spIdx;
                        pr.x = t.x; pr.y = t.y; pr.dir = rDir;
                        pr.power = std::max<int>(4, msR.atkDmg);
                        pr.school = 0;
                        pr.stepsLeft = dist + 1;
                        pr.isTrap = true;
                        pr.spellName = "Enemy Bolt";
                        projectiles_.push_back(std::move(pr));
                    }
                    continue;
                }
            }
            // Exact ANVIL.EXE AnimScript: state 4 = Walk (when pursuing), state 3 = Idle (when far)
            applyAnim((dist <= 6) ? 4 : 3, animTick);
            // Ranged monster spell casting when aligned in corridor (dist 2..4, clear line of sight)
            const auto& ms = RpgTables::MONSTER_STATS[m.monsterType < 50 ? m.monsterType : 0];
            if (ms.rangedSpell >= 0 && ms.rangedChance > 0 && dist >= 2 && dist <= 4 &&
                (dx == 0 || dy == 0) && nowMs - m.lastAttackMs >= 2600) {
                int rdir = (dx == 0) ? ((dy < 0) ? 0 : 2) : ((dx > 0) ? 1 : 3);
                bool los = true;
                for (int s = 1; s < dist; ++s) {
                    int cx = (t.x + DIR_DX[rdir] * s) & 63;
                    int cy = (t.y + DIR_DY[rdir] * s) & 63;
                    uint8_t cc = level_.cell(cx, cy);
                    if ((cc != 0xFF && cc != 0x02) || hasClosedBarrier(cx, cy)) { los = false; break; }
                }
                if (los && (std::rand() % 100) < static_cast<int>(std::max<uint8_t>(ms.rangedChance, 20))) {
                    m.lastAttackMs = nowMs;
                    applyAnim(0, animTick);
                    castSpellById(ms.rangedSpell, t.x, t.y, rdir, true);
                    continue;
                }
            }
            if (dist > 1 && dist <= 6 && nowMs - m.lastMoveMs >= 1100) {
                m.lastMoveMs = nowMs;
                int stepX = (dx > 0) ? 1 : (dx < 0 ? -1 : 0);
                int stepY = (dy > 0) ? 1 : (dy < 0 ? -1 : 0);
                int nx = t.x, ny = t.y;
                if (std::abs(dx) >= std::abs(dy) && stepX != 0 && level_.isWalkable(t.x + stepX, t.y) &&
                    !(level_.flagsAt(t.x + stepX, t.y) & 0x80)) {
                    nx = (t.x + stepX) & 63;
                } else if (stepY != 0 && level_.isWalkable(t.x, t.y + stepY) &&
                           !(level_.flagsAt(t.x, t.y + stepY) & 0x80)) {
                    ny = (t.y + stepY) & 63;
                }
                if ((nx != t.x || ny != t.y) && !(nx == player_.x && ny == player_.y)) {
                    int ox = t.x, oy = t.y;
                    level_.moveThing(m.thingIdx, nx, ny);
                    triggerVm_.onCellLeft(ox, oy);
                    triggerVm_.onCellEntered(nx, ny);
                }
            }
        }
    }
}

bool Game::saveGame(int slot) {
    std::error_code ec;
    fs::create_directories("saves", ec);
    char path[64];
    std::snprintf(path, sizeof(path), "saves/save%02d.bin", slot);
    FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    uint32_t magic = 0x414F4432u; // v2 full state serialization
    std::fwrite(&magic, 4, 1, f);
    std::fwrite(&player_.heroIndex, sizeof(int), 1, f);
    std::fwrite(&player_.levelId, sizeof(int), 1, f);
    std::fwrite(&player_.x, sizeof(int), 1, f);
    std::fwrite(&player_.y, sizeof(int), 1, f);
    std::fwrite(&player_.dir, sizeof(int), 1, f);
    std::fwrite(&player_.hp, sizeof(int), 1, f);
    std::fwrite(&player_.maxHp, sizeof(int), 1, f);
    std::fwrite(&player_.sp, sizeof(int), 1, f);
    std::fwrite(&player_.maxSp, sizeof(int), 1, f);
    std::fwrite(&player_.strength, sizeof(int), 1, f);
    std::fwrite(&player_.stamina, sizeof(int), 1, f);
    std::fwrite(&player_.agility, sizeof(int), 1, f);
    std::fwrite(&player_.power, sizeof(int), 1, f);
    std::fwrite(&player_.weaponXp, sizeof(int), 1, f);
    std::fwrite(&player_.magicXp, sizeof(int), 1, f);
    std::fwrite(&player_.weaponLevel, sizeof(int), 1, f);
    std::fwrite(&player_.magicLevel, sizeof(int), 1, f);
    std::fwrite(&player_.skillPoints, sizeof(int), 1, f);
    std::fwrite(&player_.equippedWeapon, sizeof(int16_t), 1, f);
    std::fwrite(&player_.equippedArmor, sizeof(int16_t), 1, f);
    std::fwrite(&player_.selectedSpellBookIdx, sizeof(int), 1, f);
    std::fwrite(player_.weaponSkills.data(), sizeof(uint8_t), 4, f);
    std::fwrite(player_.magicSchools.data(), sizeof(uint8_t), 7, f);
    uint8_t spells[24] = {};
    for (int i = 0; i < 24; ++i) spells[i] = player_.knownSpells[i] ? 1 : 0;
    std::fwrite(spells, 1, 24, f);
    uint32_t invCnt = static_cast<uint32_t>(player_.inventory.size());
    std::fwrite(&invCnt, 4, 1, f);
    if (invCnt > 0) std::fwrite(player_.inventory.data(), sizeof(uint16_t), invCnt, f);
    uint32_t jCnt = static_cast<uint32_t>(player_.journal.size());
    std::fwrite(&jCnt, 4, 1, f);
    if (jCnt > 0) std::fwrite(player_.journal.data(), sizeof(int), jCnt, f);
    uint32_t varCnt = static_cast<uint32_t>(anvilDat_.vars.size());
    std::fwrite(&varCnt, 4, 1, f);
    if (varCnt > 0) std::fwrite(anvilDat_.vars.data(), sizeof(int16_t), varCnt, f);
    std::fwrite(level_.mapFlags.data(), 1, level_.mapFlags.size(), f);
    // Persist overworld position, poison status, and all 59 NPC encounter states (topics + visitCount)
    std::fwrite(&player_.outsideNode, sizeof(int), 1, f);
    std::fwrite(&player_.outsideHeading, sizeof(int), 1, f);
    uint8_t pois = player_.poisoned ? 1 : 0;
    std::fwrite(&pois, 1, 1, f);
    uint32_t encCnt = static_cast<uint32_t>(anvilDat_.encounters.size());
    std::fwrite(&encCnt, 4, 1, f);
    for (const auto& e : anvilDat_.encounters) {
        for (int t = 0; t < 16; ++t) {
            std::fwrite(&e.topics[t].flags, 1, 1, f);
            std::fwrite(&e.topics[t].topicId, 1, 1, f);
        }
        std::fwrite(&e.visitCount, 1, 1, f);
    }
    // Extended tail v2b: equipped amulet + pouch/chest container contents
    std::fwrite(&player_.equippedAmulet, sizeof(int16_t), 1, f);
    uint32_t contCnt = static_cast<uint32_t>(player_.containerContents.size());
    std::fwrite(&contCnt, 4, 1, f);
    for (const auto& kv : player_.containerContents) {
        uint16_t cid = kv.first;
        uint32_t sz = static_cast<uint32_t>(kv.second.size());
        std::fwrite(&cid, sizeof(uint16_t), 1, f);
        std::fwrite(&sz, 4, 1, f);
        if (sz > 0) std::fwrite(kv.second.data(), sizeof(uint16_t), sz, f);
    }
    // Extended tail v2c ("LVL1"): serialize current level + all visited cached floors (dead monsters, opened doors, switches, loot)
    if (level_.levelId >= 0) levelCache_[level_.levelId] = level_;
    uint32_t lvlTag = 0x4C564C31u; // "LVL1"
    uint32_t lvlCnt = static_cast<uint32_t>(levelCache_.size());
    std::fwrite(&lvlTag, 4, 1, f);
    std::fwrite(&lvlCnt, 4, 1, f);
    for (const auto& kv : levelCache_) {
        const auto& lv = kv.second;
        std::fwrite(&lv.levelId, sizeof(int), 1, f);
        std::fwrite(lv.mapFlags.data(), 1, lv.mapFlags.size(), f);
        std::fwrite(lv.cellThingHead.data(), sizeof(uint16_t), lv.cellThingHead.size(), f);
        uint32_t tCnt = static_cast<uint32_t>(lv.things.size());
        std::fwrite(&tCnt, 4, 1, f);
        std::fwrite(lv.things.data(), sizeof(Thing), tCnt, f);
        uint32_t mCnt = static_cast<uint32_t>(lv.monsters.size());
        std::fwrite(&mCnt, 4, 1, f);
        for (const auto& m : lv.monsters) {
            uint8_t act = m.active ? 1 : 0;
            std::fwrite(&act, 1, 1, f);
            std::fwrite(&m.hp, sizeof(int), 1, f);
            std::fwrite(&m.animState, 1, 1, f);
            uint32_t lsz = static_cast<uint32_t>(m.lootItems.size());
            std::fwrite(&lsz, 4, 1, f);
            if (lsz > 0) std::fwrite(m.lootItems.data(), sizeof(uint16_t), lsz, f);
        }
    }
    // Extended tail v2d ("NOT1"): Automap cell text annotations
    uint32_t noteTag = 0x4E4F5431u; // "NOT1"
    uint32_t noteCnt = static_cast<uint32_t>(player_.mapNotes.size());
    std::fwrite(&noteTag, 4, 1, f);
    std::fwrite(&noteCnt, 4, 1, f);
    for (const auto& kv : player_.mapNotes) {
        uint32_t key = kv.first;
        uint16_t len = static_cast<uint16_t>(std::min<size_t>(kv.second.size(), 64));
        std::fwrite(&key, 4, 1, f);
        std::fwrite(&len, 2, 1, f);
        if (len > 0) std::fwrite(kv.second.data(), 1, len, f);
    }
    std::fclose(f);
    logMessage(loc_.fmt("log.saved", {std::to_string(slot)}));
    return true;
}

bool Game::loadGame(int slot) {
    char path[64];
    std::snprintf(path, sizeof(path), "saves/save%02d.bin", slot);
    FILE* f = std::fopen(path, "rb");
    if (!f) {
        logMessage(loc_.fmt("log.no_save", {std::to_string(slot)}));
        return false;
    }
    levelCache_.clear();
    level_.levelId = -1;
    uint32_t magic = 0;
    std::fread(&magic, 4, 1, f);
    if (magic != 0x414F4432u && magic != 0x414F4453u) { std::fclose(f); return false; }
    int lid = 0, px = 0, py = 0, pdir = 0;
    std::fread(&player_.heroIndex, sizeof(int), 1, f);
    std::fread(&lid, sizeof(int), 1, f);
    std::fread(&px, sizeof(int), 1, f);
    std::fread(&py, sizeof(int), 1, f);
    std::fread(&pdir, sizeof(int), 1, f);
    std::fread(&player_.hp, sizeof(int), 1, f);
    std::fread(&player_.maxHp, sizeof(int), 1, f);
    std::fread(&player_.sp, sizeof(int), 1, f);
    std::fread(&player_.maxSp, sizeof(int), 1, f);
    if (magic == 0x414F4432u) {
        std::fread(&player_.strength, sizeof(int), 1, f);
        std::fread(&player_.stamina, sizeof(int), 1, f);
        std::fread(&player_.agility, sizeof(int), 1, f);
        std::fread(&player_.power, sizeof(int), 1, f);
    }
    std::fread(&player_.weaponXp, sizeof(int), 1, f);
    std::fread(&player_.magicXp, sizeof(int), 1, f);
    if (magic == 0x414F4432u) {
        std::fread(&player_.weaponLevel, sizeof(int), 1, f);
        std::fread(&player_.magicLevel, sizeof(int), 1, f);
        std::fread(&player_.skillPoints, sizeof(int), 1, f);
        std::fread(&player_.equippedWeapon, sizeof(int16_t), 1, f);
        std::fread(&player_.equippedArmor, sizeof(int16_t), 1, f);
        std::fread(&player_.selectedSpellBookIdx, sizeof(int), 1, f);
        std::fread(player_.weaponSkills.data(), sizeof(uint8_t), 4, f);
        std::fread(player_.magicSchools.data(), sizeof(uint8_t), 7, f);
        uint8_t spells[24] = {};
        std::fread(spells, 1, 24, f);
        for (int i = 0; i < 24; ++i) player_.knownSpells[i] = (spells[i] != 0);
    }
    uint32_t invCnt = 0;
    std::fread(&invCnt, 4, 1, f);
    uint32_t invRead = std::min<uint32_t>(invCnt, 1024);
    player_.inventory.resize(invRead);
    if (invRead > 0) std::fread(player_.inventory.data(), sizeof(uint16_t), invRead, f);
    if (invCnt > invRead) std::fseek(f, static_cast<long>((invCnt - invRead) * sizeof(uint16_t)), SEEK_CUR);
    std::vector<uint8_t> savedFlags;
    if (magic == 0x414F4432u) {
        uint32_t jCnt = 0;
        std::fread(&jCnt, 4, 1, f);
        uint32_t jRead = std::min<uint32_t>(jCnt, 1024);
        player_.journal.resize(jRead);
        if (jRead > 0) std::fread(player_.journal.data(), sizeof(int), jRead, f);
        if (jCnt > jRead) std::fseek(f, static_cast<long>((jCnt - jRead) * sizeof(int)), SEEK_CUR);
        uint32_t varCnt = 0;
        std::fread(&varCnt, 4, 1, f);
        uint32_t varRead = std::min<uint32_t>(varCnt, static_cast<uint32_t>(anvilDat_.vars.size()));
        if (varRead > 0) std::fread(anvilDat_.vars.data(), sizeof(int16_t), varRead, f);
        if (varCnt > varRead) std::fseek(f, static_cast<long>((varCnt - varRead) * sizeof(int16_t)), SEEK_CUR);
        savedFlags.resize(4096);
        if (std::fread(savedFlags.data(), 1, 4096, f) != 4096) savedFlags.clear();
        // Optional extended tail: overworld position, poison, and encounter states
        int oNode = 0, oHdg = 0;
        uint8_t pois = 0;
        uint32_t encCnt = 0;
        if (std::fread(&oNode, sizeof(int), 1, f) == 1 &&
            std::fread(&oHdg, sizeof(int), 1, f) == 1 &&
            std::fread(&pois, 1, 1, f) == 1 &&
            std::fread(&encCnt, 4, 1, f) == 1) {
            player_.outsideNode = oNode;
            player_.outsideHeading = oHdg;
            player_.poisoned = (pois != 0);
            for (uint32_t i = 0; i < encCnt && i < anvilDat_.encounters.size(); ++i) {
                auto& e = anvilDat_.encounters[i];
                for (int t = 0; t < 16; ++t) {
                    std::fread(&e.topics[t].flags, 1, 1, f);
                    std::fread(&e.topics[t].topicId, 1, 1, f);
                }
                std::fread(&e.visitCount, 1, 1, f);
            }
            int16_t eqAm = -1;
            uint32_t contCnt = 0;
            player_.containerContents.clear();
            if (std::fread(&eqAm, sizeof(int16_t), 1, f) == 1 && std::fread(&contCnt, 4, 1, f) == 1) {
                player_.equippedAmulet = eqAm;
                for (uint32_t c = 0; c < contCnt && c < 16; ++c) {
                    uint16_t cid = 0;
                    uint32_t sz = 0;
                    if (std::fread(&cid, sizeof(uint16_t), 1, f) == 1 && std::fread(&sz, 4, 1, f) == 1) {
                        sz = std::min<uint32_t>(sz, 32);
                        auto& vec = player_.containerContents[cid];
                        vec.resize(sz);
                        if (sz > 0) std::fread(vec.data(), sizeof(uint16_t), sz, f);
                    }
                }
                // Optional extended tail v2c ("LVL1"): restore visited floor entity states
                uint32_t lvlTag = 0, lvlCnt = 0;
                if (std::fread(&lvlTag, 4, 1, f) == 1 && lvlTag == 0x4C564C31u &&
                    std::fread(&lvlCnt, 4, 1, f) == 1) {
                    for (uint32_t li = 0; li < lvlCnt && li < 32; ++li) {
                        int clid = -1;
                        if (std::fread(&clid, sizeof(int), 1, f) != 1) break;
                        DungeonLevel lv;
                        if (!lv.load(vfs_, clid)) break;
                        std::fread(lv.mapFlags.data(), 1, lv.mapFlags.size(), f);
                        std::fread(lv.cellThingHead.data(), sizeof(uint16_t), lv.cellThingHead.size(), f);
                        uint32_t tCnt = 0;
                        if (std::fread(&tCnt, 4, 1, f) == 1 && tCnt <= lv.things.size()) {
                            std::fread(lv.things.data(), sizeof(Thing), tCnt, f);
                        }
                        uint32_t mCnt = 0;
                        if (std::fread(&mCnt, 4, 1, f) == 1) {
                            for (uint32_t mi = 0; mi < mCnt; ++mi) {
                                uint8_t act = 0, aSt = 3;
                                int mhp = 0;
                                uint32_t lsz = 0;
                                std::fread(&act, 1, 1, f);
                                std::fread(&mhp, sizeof(int), 1, f);
                                std::fread(&aSt, 1, 1, f);
                                std::fread(&lsz, 4, 1, f);
                                std::vector<uint16_t> loot(std::min<uint32_t>(lsz, 32));
                                if (!loot.empty()) std::fread(loot.data(), sizeof(uint16_t), loot.size(), f);
                                if (mi < lv.monsters.size()) {
                                    lv.monsters[mi].active = (act != 0);
                                    lv.monsters[mi].hp = mhp;
                                    lv.monsters[mi].animState = aSt;
                                    lv.monsters[mi].lootItems = std::move(loot);
                                }
                            }
                        }
                        levelCache_[clid] = std::move(lv);
                    }
                    uint32_t noteTag = 0, noteCnt = 0;
                    player_.mapNotes.clear();
                    if (std::fread(&noteTag, 4, 1, f) == 1 && noteTag == 0x4E4F5431u &&
                        std::fread(&noteCnt, 4, 1, f) == 1) {
                        for (uint32_t ni = 0; ni < noteCnt && ni < 256; ++ni) {
                            uint32_t key = 0;
                            uint16_t len = 0;
                            if (std::fread(&key, 4, 1, f) == 1 && std::fread(&len, 2, 1, f) == 1) {
                                len = std::min<uint16_t>(len, 64);
                                std::string s(len, '\0');
                                if (len > 0) std::fread(&s[0], 1, len, f);
                                player_.mapNotes[key] = std::move(s);
                            }
                        }
                    }
                }
            }
        }
    }
    std::fclose(f);
    player_.name = res_.getString(static_cast<uint16_t>(733 + std::clamp(player_.heroIndex, 0, 4)));
    if (player_.name.empty()) player_.name = HERO_NAMES[std::clamp(player_.heroIndex, 0, 4)];
    enterLevel(lid, px, py, pdir);
    // Ensure all NPCs have valid AnimScript frames/overlays (handles legacy saves cleanly)
    bool needsNpcInit = false;
    for (const auto& m : level_.monsters) {
        if (m.active && m.isNpc && m.overlayResId == 0) { needsNpcInit = true; break; }
    }
    if (needsNpcInit) initLevelNpcs();
    if (savedFlags.size() == level_.mapFlags.size()) {
        std::memcpy(level_.mapFlags.data(), savedFlags.data(), savedFlags.size());
    }
    logMessage(loc_.fmt("log.loaded", {std::to_string(slot)}));
    return true;
}

void Game::loadOptions() {
    // Exact ANVIL.EXE 7-byte OPTIONS.DAT layout (0x812ec..0x812f2): uint32 flags, uint8 vol, int8 bal, int8 bright
    uint8_t buf[7] = {};
    bool loaded = false;
    if (FILE* f = std::fopen("saves/options.dat", "rb")) {
        loaded = (std::fread(buf, 1, 7, f) == 7);
        std::fclose(f);
    } else if (FILE* f2 = std::fopen((vfs_.dataDir() + "/DATA/OPTIONS.DAT").c_str(), "rb")) {
        loaded = (std::fread(buf, 1, 7, f2) == 7);
        std::fclose(f2);
    }
    if (loaded) {
        uint32_t fl = static_cast<uint32_t>(buf[0]) | (static_cast<uint32_t>(buf[1]) << 8) |
                      (static_cast<uint32_t>(buf[2]) << 16) | (static_cast<uint32_t>(buf[3]) << 24);
        optFlags_ = fl;
        optVolume_ = std::clamp<int>(buf[4], 0, 80);
        optBalance_ = std::clamp<int>(static_cast<int8_t>(buf[5]), -40, 40);
        optBrightness_ = std::clamp<int>(static_cast<int8_t>(buf[6]), -40, 40);
        video_.setBrightness(static_cast<int8_t>(optBrightness_));
        applyOptionsAudio();
    }
}

void Game::saveOptions() {
    std::filesystem::create_directories("saves");
    if (FILE* f = std::fopen("saves/options.dat", "wb")) {
        uint8_t buf[7];
        buf[0] = static_cast<uint8_t>(optFlags_ & 0xFFu);
        buf[1] = static_cast<uint8_t>((optFlags_ >> 8) & 0xFFu);
        buf[2] = static_cast<uint8_t>((optFlags_ >> 16) & 0xFFu);
        buf[3] = static_cast<uint8_t>((optFlags_ >> 24) & 0xFFu);
        buf[4] = static_cast<uint8_t>(std::clamp(optVolume_, 0, 80));
        buf[5] = static_cast<uint8_t>(static_cast<int8_t>(std::clamp(optBalance_, -40, 40)));
        buf[6] = static_cast<uint8_t>(static_cast<int8_t>(std::clamp(optBrightness_, -40, 40)));
        std::fwrite(buf, 1, 7, f);
        std::fclose(f);
    }
}

void Game::handleEvents() {
    SysEvent ev;
    while (sysPollEvent(ev)) {
        if (ev.type == SysEventType::Quit) {
            running_ = false;
            return;
        }
        if (ev.type == SysEventType::MouseUp) {
            if (optDragSlider_ != 0) saveOptions();
            optDragSlider_ = 0;
            automapDragging_ = false;
        }
        if (ev.type == SysEventType::MouseMove) {
            mouseX_ = ev.mouseX;
            mouseY_ = ev.mouseY;
            if (mode_ == GameMode::HeroSelect) {
                heroHover_ = heroAtX(mouseX_);
            } else if (mode_ == GameMode::TitleMenu) {
                if (mouseX_ >= 247 && mouseY_ < 100) titleSelection_ = 0;
                else if (mouseX_ < 72 && mouseY_ < 100) titleSelection_ = 1;
                else if (mouseX_ < 72 && mouseY_ >= 100) titleSelection_ = 2;
                else if (mouseX_ >= 247 && mouseY_ >= 100) titleSelection_ = 3;
            } else if (mode_ == GameMode::Automap && automapDragging_) {
                automapPanX_ = std::clamp(automapDragOrigPanX_ - (mouseX_ - automapDragStartX_) / 8, -32, 32);
                automapPanY_ = std::clamp(automapDragOrigPanY_ - (mouseY_ - automapDragStartY_) / 8, -32, 32);
            } else if (mode_ == GameMode::Options && optDragSlider_ != 0) {
                if (optDragSlider_ == 1) {
                    optVolume_ = std::clamp(80 - (mouseY_ - 53), 0, 80);
                    applyOptionsAudio();
                } else if (optDragSlider_ == 2) {
                    optBalance_ = std::clamp(40 - (mouseY_ - 53), -40, 40);
                    applyOptionsAudio();
                } else if (optDragSlider_ == 3) {
                    optBrightness_ = std::clamp(40 - (mouseY_ - 67), -40, 40);
                    video_.setBrightness(static_cast<int8_t>(optBrightness_));
                }
            }
        }
        if (ev.type == SysEventType::TextInput) {
            if (mode_ == GameMode::HeroSelect && heroCustomizeMode_ && ev.textChar >= 32 && ev.textChar <= 126) {
                if (heroCustomName_.size() < 16) heroCustomName_.push_back(ev.textChar);
            } else if (mode_ == GameMode::Automap && automapEditingNote_ && ev.textChar >= 32 && ev.textChar <= 126) {
                if (automapNoteDraft_.size() < 36) automapNoteDraft_.push_back(ev.textChar);
            }
            continue;
        }
        if (ev.type == SysEventType::KeyDown) {
            SysKey k = ev.key;
            if (k == SysKey::F11 || (k == SysKey::Return && ev.modAlt)) {
                video_.toggleFullscreen();
                continue;
            }
            if (k == SysKey::N && ev.modCtrl) {
                audio_.setMuted(!audio_.isMuted());
                continue;
            }

            if (mode_ == GameMode::Intro) {
                if (k == SysKey::Escape) {
                    audio_.stopAllPcm();
                    cutsceneIdx_ = cutsceneQueue_.size();
                    advanceCutscene();
                } else if (k == SysKey::Space || k == SysKey::Return) {
                    audio_.stopAllPcm();
                    advanceCutscene();
                }
                continue;
            }

            if (mode_ == GameMode::TitleMenu) {
                if (k == SysKey::Up || k == SysKey::W) titleSelection_ = (titleSelection_ + 3) % 4;
                else if (k == SysKey::Down || k == SysKey::S) titleSelection_ = (titleSelection_ + 1) % 4;
                else if (k == SysKey::Return || k == SysKey::Space) {
                    playSfx(1);
                    if (titleSelection_ == 0) mode_ = GameMode::HeroSelect;
                    else if (titleSelection_ == 1) { if (!loadGame(0)) mode_ = GameMode::HeroSelect; }
                    else if (titleSelection_ == 2) startIntroSequence();
                    else running_ = false;
                } else if (k == SysKey::Escape) running_ = false;
                continue;
            }

            if (mode_ == GameMode::HeroSelect) {
                if (heroCustomizeMode_ && k == SysKey::Backspace) {
                    if (!heroCustomName_.empty()) heroCustomName_.pop_back();
                } else if (k == SysKey::Left || k == SysKey::A) {
                    if (!heroCustomizeMode_) {
                        heroHover_ = (heroHover_ + 4) % 5;
                        heroSelected_ = heroHover_;
                        heroDetailOpen_ = false;
                    }
                } else if (k == SysKey::Right || k == SysKey::D) {
                    if (!heroCustomizeMode_) {
                        heroHover_ = (heroHover_ + 1) % 5;
                        heroSelected_ = heroHover_;
                        heroDetailOpen_ = false;
                    }
                } else if (k == SysKey::Return || (k == SysKey::Space && !heroCustomizeMode_)) {
                    playSfx(1);
                    startNewGame(heroSelected_ >= 0 ? heroSelected_ : heroHover_);
                } else if (k == SysKey::Escape) {
                    if (heroCustomizeMode_) { heroCustomizeMode_ = false; heroCustomName_.clear(); }
                    else if (heroDetailOpen_) heroDetailOpen_ = false;
                    else mode_ = GameMode::TitleMenu;
                }
                continue;
            }

            if (mode_ == GameMode::Options) {
                if (k == SysKey::Escape) {
                    mode_ = GameMode::Dungeon;
                    renderer_.onLevelLoaded(level_);
                }
                continue;
            }
            if (mode_ == GameMode::SaveLoad) {
                if (k == SysKey::Escape) {
                    mode_ = saveLoadFromTitle_ ? GameMode::TitleMenu : GameMode::Dungeon;
                    if (mode_ == GameMode::Dungeon) renderer_.onLevelLoaded(level_);
                } else if (k == SysKey::Up || k == SysKey::W) {
                    if (saveSelected_ > 0) saveSelected_--;
                    if (saveSelected_ < saveScroll_) saveScroll_ = saveSelected_;
                } else if (k == SysKey::Down || k == SysKey::S) {
                    if (saveSelected_ < 9) saveSelected_++;
                    if (saveSelected_ >= saveScroll_ + 5) saveScroll_ = saveSelected_ - 4;
                } else if (k == SysKey::Return) {
                    playSfx(1);
                    if (saveLoadFromTitle_) {
                        if (loadGame(saveSelected_)) saveLoadFromTitle_ = false;
                    } else {
                        saveGame(saveSelected_);
                    }
                }
                continue;
            }
            if (mode_ == GameMode::Automap) {
                uint32_t cellKey = (static_cast<uint32_t>(player_.levelId & 0x3F) << 12) |
                                   (static_cast<uint32_t>(player_.y & 63) << 6) |
                                   static_cast<uint32_t>(player_.x & 63);
                if (automapEditingNote_) {
                    if (k == SysKey::Escape) {
                        automapEditingNote_ = false;
                        automapNoteDraft_.clear();
                    } else if (k == SysKey::Return) {
                        if (automapNoteDraft_.empty()) player_.mapNotes.erase(cellKey);
                        else player_.mapNotes[cellKey] = automapNoteDraft_;
                        automapEditingNote_ = false;
                        automapNoteDraft_.clear();
                        playSfx(1);
                    } else if (k == SysKey::Backspace && !automapNoteDraft_.empty()) {
                        automapNoteDraft_.pop_back();
                    }
                    continue;
                }
                if (k == SysKey::M || k == SysKey::Tab || k == SysKey::Escape) {
                    automapPanX_ = automapPanY_ = 0;
                    automapDragging_ = false;
                    mode_ = GameMode::Dungeon;
                    renderer_.onLevelLoaded(level_);
                } else if (k == SysKey::N) {
                    automapEditingNote_ = true;
                    auto it = player_.mapNotes.find(cellKey);
                    automapNoteDraft_ = (it != player_.mapNotes.end()) ? it->second : "";
                } else if (k == SysKey::Left || k == SysKey::A) {
                    automapPanX_ = std::max(-32, automapPanX_ - 2);
                } else if (k == SysKey::Right || k == SysKey::D) {
                    automapPanX_ = std::min(32, automapPanX_ + 2);
                } else if (k == SysKey::Up || k == SysKey::W) {
                    automapPanY_ = std::max(-32, automapPanY_ - 2);
                } else if (k == SysKey::Down || k == SysKey::S) {
                    automapPanY_ = std::min(32, automapPanY_ + 2);
                } else if (k == SysKey::Space) {
                    automapPanX_ = automapPanY_ = 0;
                }
                continue;
            }
            if (mode_ == GameMode::Journal) {
                if (k == SysKey::J || k == SysKey::Escape) {
                    mode_ = GameMode::Dungeon;
                    renderer_.onLevelLoaded(level_);
                } else if (k == SysKey::Left || k == SysKey::A) {
                    if (journalPage_ > 0) { journalPage_--; playSfx(306); }
                } else if (k == SysKey::Right || k == SysKey::D) {
                    if (journalPage_ + 1 < static_cast<int>(player_.journal.size())) { journalPage_++; playSfx(306); }
                }
                continue;
            }
            if (mode_ == GameMode::Spellbook) {
                if (k == SysKey::Escape || k == SysKey::B) {
                    mode_ = GameMode::Dungeon;
                    renderer_.onLevelLoaded(level_);
                } else if (k == SysKey::Left || k == SysKey::A) {
                    cycleSpellbook(-1);
                    playSfx(306);
                } else if (k == SysKey::Right || k == SysKey::D) {
                    cycleSpellbook(1);
                    playSfx(306);
                }
                continue;
            }
            if (mode_ == GameMode::ScrollReader) {
                if (k == SysKey::Escape || k == SysKey::Return || k == SysKey::Space) {
                    playSfx(1);
                    mode_ = scrollReaderReturnMode_;
                    if (mode_ == GameMode::Dungeon) renderer_.onLevelLoaded(level_);
                }
                continue;
            }
            if (mode_ == GameMode::Inventory) {
                if (k == SysKey::I || k == SysKey::Escape) {
                    returnHeldItemToBag();
                    mode_ = GameMode::Dungeon;
                    renderer_.onLevelLoaded(level_);
                } else if (k == SysKey::B) {
                    returnHeldItemToBag();
                    mode_ = GameMode::Spellbook;
                } else if (k == SysKey::U && !player_.inventory.empty()) {
                    useInventoryItem(player_.inventory.size() - 1);
                }
                continue;
            }
            if (mode_ == GameMode::LevelUp) {
                if (k == SysKey::Up || k == SysKey::W) levelUpCursor_ = (levelUpCursor_ + 10) % 11;
                else if (k == SysKey::Down || k == SysKey::S) levelUpCursor_ = (levelUpCursor_ + 1) % 11;
                else if ((k == SysKey::Return || k == SysKey::Space) && player_.skillPoints > 0) {
                    if (levelUpCursor_ < 4 && player_.weaponSkills[levelUpCursor_] < 10) {
                        player_.weaponSkills[levelUpCursor_]++;
                        player_.skillPoints--;
                    } else if (levelUpCursor_ >= 4 && player_.magicSchools[levelUpCursor_ - 4] < 10) {
                        player_.magicSchools[levelUpCursor_ - 4]++;
                        player_.skillPoints--;
                    }
                } else if (k == SysKey::L || k == SysKey::Escape) {
                    mode_ = GameMode::Dungeon;
                    renderer_.onLevelLoaded(level_);
                }
                continue;
            }
            if (mode_ == GameMode::Dialogue) {
                if (k == SysKey::Escape) {
                    audio_.stopSpeech();
                    dialogueQueue_.clear();
                    dialogueSpeaking_ = false;
                    dialoguePendingExit_ = false;
                    encounterVm_.endEncounter();
                } else if (k == SysKey::Space || k == SysKey::Return) {
                    if (dialogueSpeaking_) {
                        audio_.stopSpeech();
                        advanceDialogueQueue();
                    }
                } else if (k >= SysKey::Num1 && k <= SysKey::Num9 && !dialogueSpeaking_) {
                    int row = static_cast<int>(k) - static_cast<int>(SysKey::Num1);
                    auto vis = encounterVm_.visibleTopics();
                    if (row >= 0 && static_cast<size_t>(row) < vis.size()) {
                        dialogueSlidingTopic_ = vis[row].label;
                        dialogueSlideY_ = 37 + row * 10;
                        dialogueSlideAccumMs_ = 0;
                        encounterVm_.selectTopic(row);
                    }
                }
                continue;
            }
            if (mode_ == GameMode::Outside) {
                if (k == SysKey::O || k == SysKey::Escape) {
                    mode_ = GameMode::Dungeon;
                    renderer_.onLevelLoaded(level_);
                } else if (k == SysKey::Left || k == SysKey::A) {
                    player_.outsideHeading = (player_.outsideHeading + 15) & 15;
                } else if (k == SysKey::Right || k == SysKey::D) {
                    player_.outsideHeading = (player_.outsideHeading + 1) & 15;
                } else if (k == SysKey::Up || k == SysKey::W || k == SysKey::Return) {
                    travelOutside();
                }
                continue;
            }
            if (mode_ == GameMode::GameOver) {
                if (k == SysKey::Return || k == SysKey::Space || k == SysKey::Escape) mode_ = GameMode::TitleMenu;
                continue;
            }

            switch (k) {
                case SysKey::W: case SysKey::Up:    tryMove(1, 0); break;
                case SysKey::S: case SysKey::Down:  tryMove(-1, 0); break;
                case SysKey::A: case SysKey::Left:  turn(-1); break;
                case SysKey::D: case SysKey::Right: turn(1); break;
                case SysKey::Q:                     tryMove(0, -1); break;
                case SysKey::E:                     interactAhead(); break;
                case SysKey::Space:                 meleeAttack(); break;
                case SysKey::F:                     castSpell(); break;
                case SysKey::Num1: case SysKey::Num2: case SysKey::Num3:
                case SysKey::Num4: case SysKey::Num5: case SysKey::Num6: {
                    int b = static_cast<int>(k) - static_cast<int>(SysKey::Num1);
                    if (player_.knownSpells[b]) {
                        player_.selectedSpellBookIdx = b;
                        int cost = std::max(5, RpgTables::SPELL_SP_COST[RpgTables::BOOK_TO_SPELL[b]] / 8);
                        logMessage(loc_.fmt("log.spell_sel", {spellName(b), std::to_string(cost)}));
                    }
                    break;
                }
                case SysKey::M: case SysKey::Tab:   mode_ = GameMode::Automap; break;
                case SysKey::I:                     mode_ = GameMode::Inventory; break;
                case SysKey::J:                     mode_ = GameMode::Journal; break;
                case SysKey::B:                     mode_ = GameMode::Spellbook; break;
                case SysKey::L:                     mode_ = GameMode::LevelUp; break;
                case SysKey::O:                     if (!anvilDat_.outside.empty()) mode_ = GameMode::Outside; break;
                case SysKey::LeftBracket:           enterLevel((player_.levelId + 31) % 32); break;
                case SysKey::RightBracket:          enterLevel((player_.levelId + 1) % 32); break;
                case SysKey::F5:                    saveGame(0); break;
                case SysKey::F9:                    loadGame(0); break;
                case SysKey::Escape:                mode_ = GameMode::Options; break;
                default: break;
            }
        }

        if (ev.type == SysEventType::MouseDown) {
            mouseX_ = ev.mouseX;
            mouseY_ = ev.mouseY;
            if (mode_ == GameMode::Intro) {
                audio_.stopAllPcm();
                advanceCutscene();
            } else if (mode_ == GameMode::TitleMenu) {
                playSfx(1);
                if (mouseX_ >= 247 && mouseY_ < 100) mode_ = GameMode::HeroSelect;
                else if (mouseX_ < 72 && mouseY_ < 100) { saveLoadFromTitle_ = true; mode_ = GameMode::SaveLoad; }
                else if (mouseX_ < 72 && mouseY_ >= 100) startIntroSequence();
                else if (mouseX_ >= 247 && mouseY_ >= 100) running_ = false;
            } else if (mode_ == GameMode::HeroSelect) {
                if (heroCustomizeMode_) {
                    // Exact ANVIL.EXE 0x2a088..0x2a219 Customize Stats mode:
                    // Left-click stat row (y = 20..79, step 15) adds +1 (if bonus > 0 && stat < 10);
                    // Right-click subtracts -1 (if stat > baseStat).
                    if (mouseY_ >= 18 && mouseY_ < 80 && mouseX_ >= 25 && mouseX_ < 295) {
                        int row = std::clamp((mouseY_ - 18) / 15, 0, 3);
                        if (ev.mouseButton == SysMouseButton::Right) {
                            if (heroCustomStats_[row] > heroBaseStats_[row]) {
                                heroCustomStats_[row]--;
                                heroBonusPoints_++;
                            }
                        } else if (heroBonusPoints_ > 0 && heroCustomStats_[row] < 10) {
                            heroCustomStats_[row]++;
                            heroBonusPoints_--;
                        }
                    } else if (mouseY_ >= 176 && mouseX_ < 92 && heroBonusPoints_ == 0 && heroSelected_ >= 0) {
                        audio_.stopAllPcm();
                        startNewGame(heroSelected_);
                    } else if (mouseY_ >= 176 && mouseX_ >= 92 && mouseX_ < 184) {
                        // Cancel Customize -> return to More Detail
                        heroCustomizeMode_ = false;
                    }
                } else if (heroDetailOpen_) {
                    // Exact ANVIL.EXE 0x297e2..0x2982e More Detail buttons: Accept (1,177), Cancel (93,177), Customize (185,177)
                    if (mouseY_ >= 176 && mouseX_ < 92 && heroSelected_ >= 0) {
                        audio_.stopAllPcm();
                        startNewGame(heroSelected_);
                    } else if (mouseY_ >= 176 && mouseX_ >= 92 && mouseX_ < 184) {
                        heroDetailOpen_ = false;
                    } else if (mouseY_ >= 176 && mouseX_ >= 184 && mouseX_ < 276 && heroSelected_ >= 0) {
                        // Enter Customize Stats mode (0x2a088: mode=1 base stats, 10 bonus points)
                        readHeroPresetStats(heroSelected_, heroBaseStats_[0], heroBaseStats_[1], heroBaseStats_[2], heroBaseStats_[3], 1);
                        heroCustomStats_ = heroBaseStats_;
                        heroBonusPoints_ = 10;
                        heroCustomizeMode_ = true;
                    } else if (mouseY_ < 176) {
                        // Clicking another champion in More Detail switches champion's stats (0x29fe3)
                        heroSelected_ = heroAtX(mouseX_);
                        heroHover_ = heroSelected_;
                    }
                } else if (heroSelected_ >= 0 && mouseY_ >= 176 && mouseX_ < 92) {
                    // Authentic "Accept" button (bottom-left, 0x2971f)
                    audio_.stopAllPcm();
                    startNewGame(heroSelected_);
                } else if (heroSelected_ >= 0 && mouseY_ >= 176 && mouseX_ >= 92 && mouseX_ < 184) {
                    // Authentic "More Detail" button (0x2973a)
                    heroDetailOpen_ = true;
                } else if (mouseY_ < 176) {
                    // Select champion using exact visual spans, play animation once + voice RES.007[142 + hero*2] (ANVIL.EXE 0x29fc6)
                    heroSelected_ = heroAtX(mouseX_);
                    heroHover_ = heroSelected_;
                    heroDetailOpen_ = false;
                    heroCustomizeMode_ = false;
                    heroAnimActive_ = true;
                    heroAnimFrame_ = 0;
                    heroAnimTimerMs_ = 0;
                    audio_.stopAllPcm();
                    playSpeech(static_cast<uint16_t>(142 + heroSelected_ * 2));
                }
            } else if (mode_ == GameMode::Dialogue) {
                // Exact ANVIL.EXE 0x372f4..0x374fa + RES.001[213] hotspot mask:
                // Right-click exits dialogue (0x3730c -> 0x365bc).
                // Left-click while speaking skips to next line; otherwise selects topic row at x=276..319, y=36+row*10.
                if (ev.mouseButton == SysMouseButton::Right) {
                    audio_.stopSpeech();
                    dialogueQueue_.clear();
                    dialogueSpeaking_ = false;
                    dialoguePendingExit_ = false;
                    encounterVm_.endEncounter();
                } else if (ev.mouseButton == SysMouseButton::Left) {
                    if (dialogueSpeaking_) {
                        audio_.stopSpeech();
                        advanceDialogueQueue();
                    } else if (mouseX_ >= 276 && mouseY_ >= 36 && mouseY_ < 196) {
                        int row = (mouseY_ - 36) / 10;
                        auto vis = encounterVm_.visibleTopics();
                        if (row >= 0 && static_cast<size_t>(row) < vis.size()) {
                            dialogueSlidingTopic_ = vis[row].label;
                            dialogueSlideY_ = 37 + row * 10;
                            dialogueSlideAccumMs_ = 0;
                            encounterVm_.selectTopic(row);
                        }
                    }
                }
            } else if (mode_ == GameMode::Options) {
                // Exact ANVIL.EXE 0x3babc..0x3be80 + RES.001[219] Options screen hotspots
                if (ev.mouseButton == SysMouseButton::Right) {
                    if (mouseX_ >= 247 && mouseX_ <= 276 && mouseY_ >= 160) {
                        playSfx(1);
                        loadGame(0);
                    } else {
                        mode_ = GameMode::Dungeon;
                        renderer_.onLevelLoaded(level_);
                    }
                } else if (ev.mouseButton == SysMouseButton::Left) {
                    if (mouseX_ >= 247 && mouseX_ <= 273 && mouseY_ <= 27) {
                        // id=6: goto character sheet / Inventory
                        playSfx(1);
                        mode_ = GameMode::Inventory;
                    } else if (mouseX_ >= 274 && mouseY_ <= 27) {
                        // id=7: goto gaming screen / Dungeon
                        playSfx(1);
                        mode_ = GameMode::Dungeon;
                        renderer_.onLevelLoaded(level_);
                    } else if (mouseX_ >= 277 && mouseY_ >= 160) {
                        // id=5: goto automap
                        playSfx(1);
                        mode_ = GameMode::Automap;
                    } else if (mouseX_ >= 247 && mouseX_ <= 276 && mouseY_ >= 160) {
                        // id=3: save/restore game screen (ANVIL.EXE 0x3b0d5)
                        playSfx(1);
                        saveLoadFromTitle_ = false;
                        mode_ = GameMode::SaveLoad;
                    } else if (mouseX_ >= 5 && mouseX_ <= 106 && mouseY_ >= 30 && mouseY_ <= 41) {
                        // id=16: toggle hands (0x08)
                        playSfx(1); optFlags_ ^= 0x08u; saveOptions();
                    } else if (mouseX_ >= 5 && mouseX_ <= 106 && mouseY_ >= 42 && mouseY_ <= 55) {
                        // id=17: toggle spells (0x10)
                        playSfx(1); optFlags_ ^= 0x10u; saveOptions();
                    } else if (mouseX_ >= 5 && mouseX_ <= 106 && mouseY_ >= 56 && mouseY_ <= 69) {
                        // id=18: toggle automap (0x20)
                        playSfx(1); optFlags_ ^= 0x20u; saveOptions();
                    } else if (mouseX_ >= 5 && mouseX_ <= 106 && mouseY_ >= 70 && mouseY_ <= 95) {
                        // id=19: toggle icon slide (0x02)
                        playSfx(1); optFlags_ ^= 0x02u; saveOptions();
                    } else if (mouseX_ >= 5 && mouseX_ <= 106 && mouseY_ >= 133 && mouseY_ <= 161) {
                        // id=20: automap output to printer (set 0x04)
                        playSfx(1); optFlags_ |= 0x04u; saveOptions();
                    } else if (mouseX_ >= 5 && mouseX_ <= 106 && mouseY_ >= 162 && mouseY_ <= 189) {
                        // id=21: automap output to disk (clear 0x04)
                        playSfx(1); optFlags_ &= ~0x04u; saveOptions();
                    } else if (mouseX_ >= 117 && mouseX_ <= 242 && mouseY_ >= 168 && mouseY_ <= 181) {
                        // id=22: toggle voices (0x40)
                        playSfx(1); optFlags_ ^= 0x40u;
                        if (!(optFlags_ & 0x40u)) optFlags_ |= 0x80u; // ANVIL.EXE 0x3bcc0: keep subtitles on if voices off
                        saveOptions();
                    } else if (mouseX_ >= 117 && mouseX_ <= 242 && mouseY_ >= 182 && mouseY_ <= 194) {
                        // id=23: toggle subtitles (0x80)
                        playSfx(1); optFlags_ ^= 0x80u; saveOptions();
                    } else if (mouseX_ >= 143 && mouseX_ <= 166 && mouseY_ >= 48 && mouseY_ <= 140) {
                        // id=32: volume slider (0..80)
                        optDragSlider_ = 1;
                        optVolume_ = std::clamp(80 - (mouseY_ - 53), 0, 80);
                        applyOptionsAudio();
                    } else if (mouseX_ >= 211 && mouseX_ <= 234 && mouseY_ >= 48 && mouseY_ <= 140) {
                        // id=33: balance slider (-40..+40)
                        optDragSlider_ = 2;
                        optBalance_ = std::clamp(40 - (mouseY_ - 53), -40, 40);
                        applyOptionsAudio();
                    } else if (mouseX_ >= 275 && mouseX_ <= 298 && mouseY_ >= 62 && mouseY_ <= 154) {
                        // id=34: brightness slider (-40..+40)
                        optDragSlider_ = 3;
                        optBrightness_ = std::clamp(40 - (mouseY_ - 67), -40, 40);
                        video_.setBrightness(static_cast<int8_t>(optBrightness_));
                    }
                }
            } else if (mode_ == GameMode::SaveLoad) {
                // Exact ANVIL.EXE 0x3b05e..0x3b31d + RES.001[218] Save/Load screen hotspots
                if (ev.mouseButton == SysMouseButton::Right) {
                    mode_ = saveLoadFromTitle_ ? GameMode::TitleMenu : GameMode::Dungeon;
                    if (mode_ == GameMode::Dungeon) renderer_.onLevelLoaded(level_);
                } else if (ev.mouseButton == SysMouseButton::Left) {
                    if (mouseX_ <= 72 && mouseY_ <= 26) {
                        // id=8: goto main menu
                        playSfx(1);
                        mode_ = GameMode::TitleMenu;
                        playMusic(57);
                    } else if (!saveLoadFromTitle_ && mouseX_ >= 247 && mouseX_ <= 273 && mouseY_ <= 26) {
                        // id=6: goto character sheet
                        playSfx(1);
                        mode_ = GameMode::Inventory;
                    } else if (mouseX_ >= 274 && mouseY_ <= 26) {
                        // id=7: goto game (or title menu if opened from title)
                        playSfx(1);
                        mode_ = saveLoadFromTitle_ ? GameMode::TitleMenu : GameMode::Dungeon;
                        if (mode_ == GameMode::Dungeon) renderer_.onLevelLoaded(level_);
                    } else if (!saveLoadFromTitle_ && mouseX_ <= 72 && mouseY_ >= 27 && mouseY_ <= 105) {
                        // id=4: save game into highlighted slot
                        playSfx(1);
                        saveGame(saveSelected_);
                    } else if (mouseX_ >= 247 && mouseY_ >= 27 && mouseY_ <= 105) {
                        // id=5: restore game from highlighted slot
                        playSfx(1);
                        if (loadGame(saveSelected_)) saveLoadFromTitle_ = false;
                    } else if (mouseX_ >= 12 && mouseX_ <= 43 && mouseY_ >= 118 && mouseY_ <= 153) {
                        // id=2: scroll saves up
                        playSfx(1);
                        if (saveScroll_ > 0) saveScroll_--;
                    } else if (mouseX_ >= 12 && mouseX_ <= 43 && mouseY_ >= 154 && mouseY_ <= 188) {
                        // id=3: scroll saves down
                        playSfx(1);
                        if (saveScroll_ < 5) saveScroll_++;
                    } else if (mouseX_ >= 48 && mouseX_ <= 315 && mouseY_ >= 111 && mouseY_ <= 195) {
                        // id=16..20: select save slot
                        int row = std::clamp((mouseY_ - 111) / 17, 0, 4);
                        saveSelected_ = std::clamp(saveScroll_ + row, 0, 9);
                        playSfx(1);
                    }
                }
            } else if (mode_ == GameMode::Dungeon) {
                if (ev.mouseButton == SysMouseButton::Left) {
                    // HUD click targets (matching DOSBox!)
                    if (mouseX_ >= 276 && mouseY_ < 44) {
                        playSfx(1);
                        mode_ = GameMode::Inventory;
                    } else if (mouseX_ >= 276 && mouseX_ < 297 && mouseY_ >= 44 && mouseY_ < 70) {
                        meleeAttack();
                    } else if (mouseX_ >= 297 && mouseY_ >= 44 && mouseY_ < 70) {
                        castSpell();
                    } else if (mouseX_ >= 276 && mouseY_ >= 150) {
                        playSfx(1);
                        mode_ = GameMode::Automap;
                    } else if (mouseX_ < 70) {
                        turn(-1);
                    } else if (mouseX_ >= 250) {
                        turn(1);
                    } else if (mouseY_ >= 176) {
                        tryMove(-1, 0);
                    } else {
                        // Center viewport: attack monster, interact door/chest/switch/NPC/stairs/item, or walk forward
                        int curId = computeDungeonCursor();
                        if (curId == 19) meleeAttack();
                        else if (curId == 15 || curId == 18) interactAhead();
                        else tryMove(1, 0);
                    }
                } else if (ev.mouseButton == SysMouseButton::Right) {
                    if (mouseX_ >= 297 && mouseY_ >= 44 && mouseY_ < 70) {
                        // Right-click HUD Spell Orb box to cycle known spells in-game
                        cycleSpellbook(1);
                        playSfx(1);
                        if (player_.selectedSpellBookIdx >= 0) {
                            logMessage("Spell: " + spellName(player_.selectedSpellBookIdx).substr(0, 36));
                        }
                    } else {
                        int curId = computeDungeonCursor();
                        if (curId == 15 || curId == 18) interactAhead();
                        else castSpell();
                    }
                }
            } else if (mode_ == GameMode::Inventory) {
                // Exact ANVIL.EXE RES.001[204] 19-hotspot click-to-hold Inventory behaviour
                if (mouseX_ >= 274 && mouseY_ <= 27) {
                    // id=6: goto gaming screen
                    playSfx(1);
                    returnHeldItemToBag();
                    mode_ = GameMode::Dungeon;
                    renderer_.onLevelLoaded(level_);
                } else if (mouseX_ >= 247 && mouseX_ <= 273 && mouseY_ <= 27) {
                    // id=5: goto magic / Spellbook
                    playSfx(1);
                    returnHeldItemToBag();
                    mode_ = GameMode::Spellbook;
                } else if (mouseX_ >= 276 && mouseY_ >= 160) {
                    // id=22: goto automap
                    playSfx(1);
                    returnHeldItemToBag();
                    mode_ = GameMode::Automap;
                } else if (mouseX_ >= 247 && mouseX_ <= 275 && mouseY_ >= 129 && mouseY_ <= 153) {
                    // id=15: goto journal
                    playSfx(1);
                    returnHeldItemToBag();
                    mode_ = GameMode::Journal;
                } else if (mouseX_ >= 247 && mouseX_ <= 275 && mouseY_ >= 154 && mouseY_ <= 176) {
                    // id=19: goto options
                    playSfx(1);
                    returnHeldItemToBag();
                    mode_ = GameMode::Options;
                } else if (mouseX_ >= 247 && mouseX_ <= 275 && mouseY_ >= 177) {
                    // id=20: save/restore game
                    playSfx(1);
                    returnHeldItemToBag();
                    saveLoadFromTitle_ = false;
                    mode_ = GameMode::SaveLoad;
                } else if (mouseX_ >= 121 && mouseX_ <= 246 && mouseY_ >= 129 && mouseY_ <= 148) {
                    // id=9..14: 6 category tabs (21 px each)
                    playSfx(1);
                    invTab_ = std::clamp((mouseX_ - 121) / 21, 0, 5);
                } else if (mouseX_ >= 6 && mouseX_ <= 48 && mouseY_ >= 40 && mouseY_ <= 50) {
                    // id=1: display health/spell stats
                    playSfx(1);
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "HP: %d/%d   SP: %d/%d", player_.hp, player_.maxHp, player_.sp, player_.maxSp);
                    invInfoText_ = buf;
                } else if (mouseX_ >= 54 && mouseX_ <= 80 && mouseY_ >= 20 && mouseY_ <= 50) {
                    // id=3: examine held object (exact RES.000[0x03F8 + id] description table)
                    playSfx(1);
                    if (heldItem_ >= 0) {
                        uint16_t id = static_cast<uint16_t>(heldItem_);
                        int wt = (id < 250) ? RpgTables::ITEM_WEIGHT[id] : 1;
                        std::string extra;
                        if (id <= 0x07) extra = " AC:" + std::to_string(RpgTables::ARMOR_AC[id]);
                        else if (id >= 0x08 && id <= 0x1C) {
                            const auto& wd = RpgTables::WEAPON_DMG[std::min<int>(id - 8, 20)];
                            extra = " Dmg:" + std::to_string(wd.minDmg) + "-" + std::to_string(wd.maxDmg);
                        }
                        std::string desc = res_.getString(static_cast<uint16_t>(0x03F8 + id));
                        if (!desc.empty()) extra += " - " + desc.substr(0, 26);
                        invInfoText_ = itemName(id) + " (" + std::to_string(wt) + "Kg)" + extra;
                    } else {
                        invInfoText_ = "Pick an item to examine.";
                    }
                } else if (mouseX_ >= 85 && mouseX_ <= 111 && mouseY_ >= 20 && mouseY_ <= 50) {
                    // id=4: use held object (keep on cursor if non-consumable quest/key/scroll/container item!)
                    if (heldItem_ >= 0) {
                        uint16_t id = static_cast<uint16_t>(heldItem_);
                        playSfx(2);
                        if (useItemById(id)) heldItem_ = -1;
                    }
                } else if (mouseX_ >= 254 && mouseX_ <= 313 && mouseY_ >= 33 && mouseY_ <= 112) {
                    // id=7: Container / Pouch pane (ANVIL.EXE 0x24af4..0x24b7c, 2x3 slots)
                    playSfx(2);
                    if (openContainerId_ >= 0) {
                        auto& cont = player_.containerContents[static_cast<uint16_t>(openContainerId_)];
                        int col = std::clamp((mouseX_ - 254) / 29, 0, 1);
                        int row = std::clamp((mouseY_ - 33) / 26, 0, 2);
                        size_t cidx = static_cast<size_t>(row * 2 + col);
                        if (heldItem_ < 0) {
                            if (cidx < cont.size()) {
                                heldItem_ = static_cast<int16_t>(cont[cidx]);
                                cont.erase(cont.begin() + static_cast<ptrdiff_t>(cidx));
                                invInfoText_ = itemName(static_cast<uint16_t>(heldItem_));
                            }
                        } else if (heldItem_ != openContainerId_ && !(heldItem_ >= 0x73 && heldItem_ <= 0x78)) {
                            if (cidx < cont.size()) {
                                uint16_t swapped = cont[cidx];
                                cont[cidx] = static_cast<uint16_t>(heldItem_);
                                heldItem_ = static_cast<int16_t>(swapped);
                            } else if (cont.size() < 6) {
                                cont.push_back(static_cast<uint16_t>(heldItem_));
                                heldItem_ = -1;
                            }
                        } else {
                            invInfoText_ = "Cannot put a container inside itself.";
                        }
                    } else if (heldItem_ >= 0x73 && heldItem_ <= 0x78) {
                        openContainerId_ = heldItem_;
                        invInfoText_ = "Opened: " + itemName(static_cast<uint16_t>(heldItem_));
                    } else {
                        invInfoText_ = "To open a container, use it.";
                    }
                } else if (mouseX_ >= 4 && mouseX_ <= 116 && mouseY_ >= 51 && mouseY_ <= 196) {
                    // id=8: paperdoll put on / take off objects (armor, weapon, amulet)
                    playSfx(2);
                    if (heldItem_ >= 0) {
                        uint16_t id = static_cast<uint16_t>(heldItem_);
                        if (id <= 0x07) {
                            int16_t prev = player_.equippedArmor;
                            player_.equippedArmor = static_cast<int16_t>(id);
                            heldItem_ = prev;
                            invInfoText_ = "Equipped: " + itemName(id);
                        } else if ((id >= 0x08 && id <= 0x1B) || id == 0xC2) {
                            int16_t prev = player_.equippedWeapon;
                            player_.equippedWeapon = static_cast<int16_t>(id);
                            heldItem_ = prev;
                            invInfoText_ = "Equipped: " + itemName(id);
                        } else if (id >= 0x97 && id <= 0xA1) {
                            int16_t prev = player_.equippedAmulet;
                            player_.equippedAmulet = static_cast<int16_t>(id);
                            heldItem_ = prev;
                            invInfoText_ = "Wore: " + itemName(id);
                        } else {
                            invInfoText_ = "Cannot equip " + itemName(id);
                        }
                    } else {
                        if (player_.equippedWeapon >= 0) {
                            heldItem_ = player_.equippedWeapon;
                            player_.equippedWeapon = -1;
                            invInfoText_ = "Unequipped: " + itemName(static_cast<uint16_t>(heldItem_));
                        } else if (player_.equippedArmor >= 0) {
                            heldItem_ = player_.equippedArmor;
                            player_.equippedArmor = -1;
                            invInfoText_ = "Unequipped: " + itemName(static_cast<uint16_t>(heldItem_));
                        } else if (player_.equippedAmulet >= 0) {
                            heldItem_ = player_.equippedAmulet;
                            player_.equippedAmulet = -1;
                            invInfoText_ = "Removed: " + itemName(static_cast<uint16_t>(heldItem_));
                        }
                    }
                } else if (mouseX_ >= 276 && mouseY_ >= 129 && mouseY_ <= 159) {
                    // id=21: drop held item (or last bag item if empty-handed)
                    if (heldItem_ >= 0) {
                        uint16_t id = static_cast<uint16_t>(heldItem_);
                        heldItem_ = -1;
                        dropItemToFloor(id);
                    } else if (!player_.inventory.empty()) {
                        uint16_t id = player_.inventory.back();
                        player_.inventory.pop_back();
                        dropItemToFloor(id);
                    }
                } else if (mouseX_ >= 126 && mouseX_ <= 242 && mouseY_ >= 16 && mouseY_ <= 116) {
                    // id=23: backpack 4x3 grid — Left-click picks up / puts down / swaps with cursor; Right-click quick-uses
                    int col = std::clamp((mouseX_ - 126) / 28, 0, 3);
                    int row = std::clamp((mouseY_ - 18) / 28, 0, 2);
                    size_t idx = static_cast<size_t>(row * 4 + col);
                    if (ev.mouseButton == SysMouseButton::Right && heldItem_ < 0) {
                        if (idx < player_.inventory.size()) {
                            playSfx(2);
                            useInventoryItem(idx);
                        }
                    } else {
                        playSfx(2);
                        if (heldItem_ < 0) {
                            if (idx < player_.inventory.size()) {
                                heldItem_ = static_cast<int16_t>(player_.inventory[idx]);
                                player_.inventory.erase(player_.inventory.begin() + static_cast<ptrdiff_t>(idx));
                                invInfoText_ = itemName(static_cast<uint16_t>(heldItem_));
                            }
                        } else {
                            if (idx < player_.inventory.size()) {
                                uint16_t swapped = player_.inventory[idx];
                                player_.inventory[idx] = static_cast<uint16_t>(heldItem_);
                                heldItem_ = static_cast<int16_t>(swapped);
                            } else {
                                player_.inventory.push_back(static_cast<uint16_t>(heldItem_));
                                heldItem_ = -1;
                            }
                        }
                    }
                } else if (ev.mouseButton == SysMouseButton::Right) {
                    returnHeldItemToBag();
                    mode_ = GameMode::Dungeon;
                    renderer_.onLevelLoaded(level_);
                }
            } else if (mode_ == GameMode::Automap) {
                // Exact ANVIL.EXE RES.001[208]: left-drag pans map canvas (x < 248); right-click or mini-viewport returns to Dungeon
                if (ev.mouseButton == SysMouseButton::Right) {
                    automapPanX_ = automapPanY_ = 0;
                    automapDragging_ = false;
                    mode_ = GameMode::Dungeon;
                    renderer_.onLevelLoaded(level_);
                } else if (mouseX_ < 248) {
                    automapDragging_ = true;
                    automapDragStartX_ = mouseX_;
                    automapDragStartY_ = mouseY_;
                    automapDragOrigPanX_ = automapPanX_;
                    automapDragOrigPanY_ = automapPanY_;
                } else if (mouseX_ >= 248 && mouseX_ < 274 && mouseY_ < 28) {
                    playSfx(1);
                    automapPanX_ = automapPanY_ = 0;
                    mode_ = GameMode::Inventory;
                } else if (mouseX_ >= 254 && mouseX_ < 286 && mouseY_ >= 180) {
                    playSfx(1);
                    saveLoadFromTitle_ = false;
                    mode_ = GameMode::SaveLoad;
                } else if (mouseX_ >= 286 && mouseY_ >= 180 && !anvilDat_.outside.empty()) {
                    playSfx(1);
                    automapPanX_ = automapPanY_ = 0;
                    mode_ = GameMode::Outside;
                } else {
                    playSfx(1);
                    automapPanX_ = automapPanY_ = 0;
                    mode_ = GameMode::Dungeon;
                    renderer_.onLevelLoaded(level_);
                }
            } else if (mode_ == GameMode::Spellbook) {
                // Exact RES.001[207] Spellbook hotspots: (0..40) prev known spell, (200..231,10..43) next known spell, (268..314) close
                if (ev.mouseButton == SysMouseButton::Right || mouseX_ >= 268) {
                    playSfx(1);
                    mode_ = GameMode::Dungeon;
                    renderer_.onLevelLoaded(level_);
                } else if (mouseX_ <= 50) {
                    cycleSpellbook(-1);
                    playSfx(306);
                } else if (mouseX_ >= 198 && mouseX_ < 268) {
                    cycleSpellbook(1);
                    playSfx(306);
                } else {
                    playSfx(1);
                    mode_ = GameMode::Dungeon;
                    renderer_.onLevelLoaded(level_);
                }
            } else if (mode_ == GameMode::Outside) {
                // Exact ANVIL.EXE RES.001[209] (no exit: left 0..159, right 160..275) & RES.001[210] (has exit: left 0..49, fwd 50..247, right 248..275)
                if (mouseX_ >= 276 && mouseY_ < 36) {
                    playSfx(1);
                    mode_ = GameMode::Inventory;
                } else if (mouseX_ >= 276 && mouseY_ >= 150) {
                    playSfx(1);
                    mode_ = GameMode::Automap;
                } else if (outsideCanMoveForward()) {
                    if (mouseX_ < 50) player_.outsideHeading = (player_.outsideHeading + 15) & 15;
                    else if (mouseX_ >= 248) player_.outsideHeading = (player_.outsideHeading + 1) & 15;
                    else travelOutside();
                } else {
                    if (mouseX_ < 160) player_.outsideHeading = (player_.outsideHeading + 15) & 15;
                    else player_.outsideHeading = (player_.outsideHeading + 1) & 15;
                }
            } else if (mode_ == GameMode::GameOver) {
                playSfx(1);
                if (mouseY_ >= 96 && mouseY_ < 120) {
                    if (!loadGame(0)) mode_ = GameMode::TitleMenu;
                } else {
                    mode_ = GameMode::TitleMenu;
                    playMusic(57);
                }
            } else if (mode_ == GameMode::ScrollReader) {
                playSfx(1);
                mode_ = scrollReaderReturnMode_;
                if (mode_ == GameMode::Dungeon) renderer_.onLevelLoaded(level_);
            } else if (mode_ == GameMode::Journal) {
                // Exact ANVIL.EXE 0x31db1 + RES.001[207] Journal hotspots:
                // id=3 (0,0)-(40,199): Previous page; id=2 (200,10)-(231,43): Next page; id=1 (268,48)-(314,151): Close book
                if (ev.mouseButton == SysMouseButton::Right || (mouseX_ >= 268 && mouseX_ <= 314 && mouseY_ >= 48 && mouseY_ <= 151)) {
                    playSfx(1);
                    mode_ = GameMode::Dungeon;
                    renderer_.onLevelLoaded(level_);
                } else if (mouseX_ <= 40) {
                    if (journalPage_ > 0) { journalPage_--; playSfx(306); }
                } else if (mouseX_ >= 200 && mouseX_ <= 231 && mouseY_ >= 10 && mouseY_ <= 43) {
                    if (journalPage_ + 1 < static_cast<int>(player_.journal.size())) { journalPage_++; playSfx(306); }
                }
            } else if (mode_ == GameMode::LevelUp) {
                // Authentic ANVIL.EXE 0x3dc5e skill allocation clicks:
                // Left column (x=22..154): 4 weapon skills at y=58+i*22; Right column (x=166..298): 7 magic schools at y=58+i*15
                if (mouseY_ >= 168 && mouseX_ >= 110 && mouseX_ <= 210) {
                    playSfx(1);
                    mode_ = GameMode::Dungeon;
                    renderer_.onLevelLoaded(level_);
                } else if (mouseX_ >= 22 && mouseX_ <= 154 && mouseY_ >= 54 && mouseY_ < 142) {
                    int row = (mouseY_ - 54) / 22;
                    levelUpCursor_ = row;
                    if (ev.mouseButton == SysMouseButton::Left && player_.skillPoints > 0 && player_.weaponSkills[row] < 10) {
                        player_.weaponSkills[row]++;
                        player_.skillPoints--;
                        playSfx(1);
                    } else if (ev.mouseButton == SysMouseButton::Right && player_.weaponSkills[row] > 1) {
                        player_.weaponSkills[row]--;
                        player_.skillPoints++;
                        playSfx(1);
                    }
                } else if (mouseX_ >= 166 && mouseX_ <= 298 && mouseY_ >= 54 && mouseY_ < 159) {
                    int row = (mouseY_ - 54) / 15;
                    levelUpCursor_ = 4 + row;
                    if (ev.mouseButton == SysMouseButton::Left && player_.skillPoints > 0 && player_.magicSchools[row] < 10) {
                        player_.magicSchools[row]++;
                        player_.skillPoints--;
                        playSfx(1);
                    } else if (ev.mouseButton == SysMouseButton::Right && player_.magicSchools[row] > 0) {
                        player_.magicSchools[row]--;
                        player_.skillPoints++;
                        playSfx(1);
                    }
                } else if (ev.mouseButton == SysMouseButton::Right) {
                    mode_ = GameMode::Dungeon;
                    renderer_.onLevelLoaded(level_);
                }
            }
        }
    }
}

void Game::update(uint32_t dtMs) {
    uint32_t now = sysGetTicksMs();

    if (attackFlashMs_ > 0) attackFlashMs_ = (dtMs >= attackFlashMs_) ? 0 : (attackFlashMs_ - dtMs);
    if (hurtFlashMs_ > 0)   hurtFlashMs_   = (dtMs >= hurtFlashMs_)   ? 0 : (hurtFlashMs_ - dtMs);
    if (toastTimerMs_ > 0)  toastTimerMs_  = (dtMs >= toastTimerMs_)  ? 0 : (toastTimerMs_ - dtMs);

    if (mode_ == GameMode::HeroSelect && heroAnimActive_ && heroSelected_ >= 0) {
        // Exact ANVIL.EXE 0x66b56 animation lengths per champion
        static constexpr int HERO_ANIM_LEN[5] = {19, 16, 22, 13, 33};
        heroAnimTimerMs_ += dtMs;
        if (heroAnimTimerMs_ >= 75) {
            heroAnimTimerMs_ = 0;
            heroAnimFrame_++;
            int maxStep = HERO_ANIM_LEN[std::clamp(heroSelected_, 0, 4)];
            if (heroAnimFrame_ >= maxStep) {
                heroAnimFrame_ = 0;
                heroAnimActive_ = false;
            }
        }
    }

    if (mode_ == GameMode::Intro) {
        if (dfa_.isOpen()) {
            uint32_t elapsed = now - dfaStartTick_;
            uint32_t nextFrameDue = static_cast<uint32_t>(dfa_.currentFrame()) * dfa_.frameDelayMs();
            if (elapsed >= nextFrameDue) {
                if (!dfa_.stepFrame(video_)) {
                    advanceCutscene();
                }
            }
        } else {
            advanceCutscene();
        }
        return;
    }

    if (mode_ == GameMode::Dialogue) {
        updateNpcs(now);
        // Exact ANVIL.EXE 0x35cc1..0x35cd1 selected topic slide-up & speech queue progression
        if (!dialogueSlidingTopic_.empty() && dialogueSlideY_ > 37) {
            dialogueSlideAccumMs_ += dtMs;
            while (dialogueSlideAccumMs_ >= 16 && dialogueSlideY_ > 37) {
                dialogueSlideAccumMs_ -= 16;
                dialogueSlideY_--;
            }
        }
        if (dialogueSpeaking_) {
            dialogueLineTimerMs_ += dtMs;
            bool speechDone = audio_.isMuted()
                ? (dialogueLineTimerMs_ >= dialogueLineMinMs_)
                : (!audio_.isSpeechPlaying() && dialogueLineTimerMs_ >= 400);
            if (speechDone) {
                advanceDialogueQueue();
            }
        }
        return;
    }

    if (mode_ == GameMode::Dungeon) {
        if (stepping_) {
            stepTimerMs_ += dtMs;
            uint32_t stepDelay = (totalCarryWeight() > effectiveStrength() * 10) ? 65 : 35;
            if (stepTimerMs_ >= stepDelay) {
                stepTimerMs_ = 0;
                if (stepBack_) {
                    stepPhase_--;
                    if (stepPhase_ <= 0) {
                        stepping_ = false;
                        stepBack_ = false;
                        stepPhase_ = 0;
                    }
                } else {
                    stepPhase_++;
                    if (stepPhase_ > 3) {
                        stepping_ = false;
                        stepPhase_ = 0;
                        int ox = player_.x, oy = player_.y;
                        player_.x = stepDestX_;
                        player_.y = stepDestY_;
                        // Exact ANVIL.EXE 0x209d8..0x209fc: walking while encumbered accumulates exertion
                        int cw = totalCarryWeight();
                        if (cw > player_.strength * 8) {
                            exertionPoints_ = std::min(5000, exertionPoints_ + cw / 4);
                            exertionDecayMs_ = 5000;
                        }
                        triggerVm_.onCellLeft(ox, oy);
                        if (!checkStairsAt(player_.x, player_.y)) {
                            triggerVm_.onCellEntered(player_.x, player_.y);
                        }
                    }
                }
            }
        }
        if (turning_) {
            turnTimerMs_ += dtMs;
            if (turnTimerMs_ >= 45) {
                turnTimerMs_ = 0;
                turnStepIdx_++;
                if (turnStepIdx_ >= 3) {
                    turning_ = false;
                    player_.dir = turnFinalDir_;
                }
            }
        }

        updateDoorAnimations(dtMs);
        updateNpcs(now);
        updateProjectiles(dtMs);

        // Continuous sliding blocks (LevelTriggerVM opcodes 5/6/7)
        static uint32_t slideAccum = 0;
        slideAccum += dtMs;
        if (slideAccum >= 220) {
            slideAccum = 0;
            for (int i = 0; i < DungeonLevel::MAX_THINGS; ++i) {
                auto& bt = level_.things[i];
                if (bt.type == Thing::TYPE_TRAP && (bt.flags & 0x02u) && bt.aux >= 0 && bt.aux < 4) {
                    int nx = (bt.x + DIR_DX[bt.aux & 3]) & 63;
                    int ny = (bt.y + DIR_DY[bt.aux & 3]) & 63;
                    if (level_.isWalkable(nx, ny) && !(nx == player_.x && ny == player_.y)) {
                        int ox = bt.x, oy = bt.y;
                        level_.moveThing(i, nx, ny);
                        triggerVm_.onCellLeft(ox, oy);
                        triggerVm_.onCellEntered(nx, ny);
                    } else {
                        bt.flags &= ~0x02u;
                    }
                }
            }
        }

        // Exact ANVIL.EXE 0x1d017..0x1d04c: resting exertion recovery (-100 every 5s)
        if (exertionPoints_ > 0) {
            if (exertionDecayMs_ > dtMs) {
                exertionDecayMs_ -= dtMs;
            } else {
                exertionPoints_ = std::max(0, exertionPoints_ - 100);
                exertionDecayMs_ = 5000;
            }
        }

        // Exact ANVIL.EXE 0x33ec0..0x34055 first-person weapon swing animation & frame-2 hit impact
        if (swingActive_) {
            swingTimerMs_ += dtMs;
            if (swingTimerMs_ >= 65) {
                swingTimerMs_ = 0;
                swingFrame_++;
                if (!swingImpactDone_ && swingFrame_ >= 2) {
                    swingImpactDone_ = true;
                    resolveMeleeHit();
                }
                if (swingFrame_ >= swingNumFrames_) {
                    if (!swingImpactDone_) {
                        swingImpactDone_ = true;
                        resolveMeleeHit();
                    }
                    swingActive_ = false;
                }
            }
        }

        // Decay active utility spell & potion buff timers
        auto decayBuff = [&](uint32_t& ms) { ms = (ms > dtMs) ? (ms - dtMs) : 0; };
        decayBuff(player_.graniteWardMs);
        decayBuff(player_.fireHavenMs);
        decayBuff(player_.reflectionsMs);
        decayBuff(player_.strengthBuffMs);
        decayBuff(player_.staminaBuffMs);
        decayBuff(player_.agilityBuffMs);
        decayBuff(player_.rageBuffMs);
        decayBuff(player_.shadowCloakMs);
        decayBuff(player_.soulLinkMs);

        static uint32_t regenAccum = 0;
        regenAccum += dtMs;
        if (regenAccum >= 2500) {
            regenAccum = 0;
            int spGain = (player_.equippedAmulet == 0xA0) ? 2 : 1; // Amulet of Power Regeneration
            int hpGain = (player_.equippedAmulet == 0xA1) ? 2 : 1; // Amulet of Strength and Hale
            if (player_.sp < player_.maxSp) player_.sp = std::min(player_.maxSp, player_.sp + spGain);
            if (player_.hp < player_.maxHp && !player_.poisoned) player_.hp = std::min(player_.maxHp, player_.hp + hpGain);
        }

        // Poison tick every 4 seconds when poisoned
        if (player_.poisoned) {
            static uint32_t poisonAccum = 0;
            poisonAccum += dtMs;
            if (poisonAccum >= 4000) {
                poisonAccum = 0;
                player_.hp = std::max(0, player_.hp - 2);
                hurtFlashMs_ = 140;
                logMessage("Poison courses through your veins (-2 HP)!");
                if (player_.hp == 0) {
                    if (player_.soulLinkMs > 0) {
                        player_.soulLinkMs = 0;
                        player_.hp = std::max(1, player_.maxHp / 3);
                        player_.poisoned = false;
                        logMessage("Soul Link saves you from poison!");
                        return;
                    }
                    const char* failDfa = hasItemAnywhere(0xBB) ? "failendb.dfa" : "failenda.dfa";
                    if (vfs_.exists(failDfa)) playCutscene({failDfa}, GameMode::GameOver);
                    else mode_ = GameMode::GameOver;
                    return;
                }
            }
        }

        updateMonsters(now);
    }
}

void Game::renderTitleMenu() {
    // Exact ANVIL.EXE 0x3bf32..0x3bff6: RES.001[202] frame 0 (base), frame 1 (Restore), frame 2 (Intro), frames 3..6 (hover)
    video_.clear(0);
    if (const D3GR* menuGr = renderer_.getD3GR(makeResId(1, 202))) {
        if (menuGr->palette().present) video_.setPaletteFromD3GR(*menuGr);
        D3GRFrame f;
        if (menuGr->decodeFrame(0, f)) video_.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
        if (menuGr->numFrames() > 1 && menuGr->decodeFrame(1, f)) video_.blitFrame(f, 0, 0, 0, 7);
        if (menuGr->numFrames() > 2 && menuGr->decodeFrame(2, f)) video_.blitFrame(f, 0, 0, 0, 7);
        int hiFrame = 3 + std::clamp(titleSelection_, 0, 3);
        if (hiFrame < menuGr->numFrames() && menuGr->decodeFrame(static_cast<uint16_t>(hiFrame), f)) {
            video_.blitFrame(f, 0, 0, 0, 7);
        }
    }
    renderCursor();
}

void Game::renderHeroSelect() {
    video_.clear(0);
    // All 5 panels (RES.001[191..195]) are opaque and overlap adjacent panels horizontally.
    // Match DOSBox: all 5 champions stand idle (frame 0) in order 0..4; only a clicked champion plays their animation once on top!
    if (const D3GR* h0 = renderer_.getD3GR(makeResId(1, 191))) {
        if (h0->palette().present) video_.setPaletteFromD3GR(*h0);
    }
    D3GRFrame f;
    int animHero = (heroAnimActive_ && heroSelected_ >= 0) ? heroSelected_ : -1;
    for (int i = 0; i < 5; ++i) {
        if (i == animHero) continue;
        if (const D3GR* h = renderer_.getD3GR(makeResId(1, static_cast<uint16_t>(191 + i)))) {
            if (h->decodeFrame(0, f)) video_.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
        }
    }
    if (animHero >= 0) {
        // Exact ANVIL.EXE 0x66aac choreographed hero animation frame sequences (0-based)
        static constexpr uint8_t HERO_ANIM_SEQ[5][33] = {
            {0, 1, 1, 2, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 3, 2, 2, 1, 1},
            {0, 1, 2, 3, 4, 4, 4, 5, 6, 7, 8, 8, 8, 3, 2, 1},
            {0, 1, 1, 2, 2, 3, 3, 3, 4, 5, 6, 7, 8, 5, 4, 3, 3, 3, 2, 2, 1, 1},
            {0, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1},
            {0, 1, 1, 2, 2, 3, 3, 4, 4, 4, 4, 4, 4, 5, 5, 6, 6, 6, 6, 6, 6, 6, 6, 5, 5, 4, 4, 3, 3, 2, 2, 1, 1},
        };
        static constexpr int HERO_ANIM_LEN[5] = {19, 16, 22, 13, 33};
        if (const D3GR* ha = renderer_.getD3GR(makeResId(1, static_cast<uint16_t>(191 + animHero)))) {
            int step = std::clamp(heroAnimFrame_, 0, HERO_ANIM_LEN[animHero] - 1);
            uint16_t fi = std::min<uint16_t>(HERO_ANIM_SEQ[animHero][step], static_cast<uint16_t>(std::max(0, static_cast<int>(ha->numFrames()) - 1)));
            if (ha->decodeFrame(fi, f)) video_.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
        }
    }
    // Authentic ANVIL.EXE 0x29651..0x29970 Hero Select / More Detail / Customize overlays:
    // Buttons appear once the champion's selection animation finishes (matching DOSBox 06_after_hero.png — no arch-covering caption when subtitles are off!)
    if (heroSelected_ >= 0 && !heroAnimActive_) {
        int h = std::clamp(heroSelected_, 0, 4);
        const D3GR* btns = renderer_.getD3GR(makeResId(1, 196));
        if (!heroDetailOpen_ && !heroCustomizeMode_) {
            if (btns) {
                if (btns->numFrames() > 2 && btns->decodeFrame(2, f)) video_.blitFrame(f, 1, 177, 0, 7);
                if (btns->decodeFrame(0, f)) video_.blitFrame(f, 93, 177, 0, 7);
            }
        } else {
            // State 2 (More Detail, 0x29757) & State 3 (Customize, 0x29838):
            // Translucent dark box (25, 15, 270, 68 or 83) shaded with shadeTable(3) over the 5-hero hall!
            int boxH = heroCustomizeMode_ ? 83 : 68;
            const uint8_t* darkLut = video_.shadeTable(3);
            uint8_t* fb = video_.fb();
            for (int y = 15; y < 15 + boxH && y < Video::SCREEN_H; ++y) {
                for (int x = 25; x < 25 + 270 && x < Video::SCREEN_W; ++x) {
                    fb[y * Video::SCREEN_W + x] = darkLut[fb[y * Video::SCREEN_W + x]];
                }
            }
            const D3GR* pipGr = renderer_.getD3GR(makeResId(1, 197)); // Exact ANVIL.EXE 0x297b7 stat pip sprite!
            D3GRFrame pipF;
            bool hasPip = (pipGr && pipGr->decodeFrame(0, pipF));
            std::array<int, 4> vals = heroCustomStats_;
            if (!heroCustomizeMode_) {
                readHeroPresetStats(h, vals[0], vals[1], vals[2], vals[3], 0);
            }
            static const char* FALLBACK_STAT[4] = {"Strength", "Stamina", "Agility", "Power"};
            for (int r = 0; r < 4; ++r) {
                int ry = 20 + r * 15;
                std::string lbl = res_.getString(static_cast<uint16_t>(647 + r)); // RES.000[0x287..0x28a]
                if (lbl.empty()) lbl = FALLBACK_STAT[r];
                video_.drawText(fontWhite_.numFrames() > 0 ? fontWhite_ : fontSmall_, 30, ry, lbl + ":", 7);
                for (int p = 0; p < vals[r] && p < 10; ++p) {
                    if (hasPip) video_.blitFrame(pipF, 100 + p * 15, ry, 0, 7);
                    else video_.fillRect(100 + p * 15, ry + 2, 10, 10, 60);
                }
            }
            if (heroCustomizeMode_) {
                std::string dispName = heroCustomName_.empty()
                    ? (res_.getString(static_cast<uint16_t>(733 + h)).empty() ? std::string(HERO_NAMES[h]) : res_.getString(static_cast<uint16_t>(733 + h)))
                    : heroCustomName_;
                const D3GR& nf = (fontGold_.numFrames() > 0) ? fontGold_ : fontSmall_;
                video_.drawText(nf, 160 - video_.measureText(nf, dispName + "_") / 2, 3, dispName + "_", 7);
                std::string bLbl = res_.getString(646); // RES.000[0x286] Bonus Points
                if (bLbl.empty()) bLbl = "Bonus";
                video_.drawText(fontWhite_.numFrames() > 0 ? fontWhite_ : fontSmall_, 30, 83, bLbl, 7);
                for (int p = 0; p < heroBonusPoints_ && p < 10; ++p) {
                    if (hasPip) video_.blitFrame(pipF, 100 + p * 15, 83, 0, 7);
                    else video_.fillRect(100 + p * 15, 83 + 2, 10, 10, 60);
                }
                if (btns) {
                    if (heroBonusPoints_ == 0 && btns->numFrames() > 6 && btns->decodeFrame(6, f)) video_.blitFrame(f, 1, 177, 0, 7);
                    if (btns->numFrames() > 4 && btns->decodeFrame(4, f)) video_.blitFrame(f, 93, 177, 0, 7);
                }
            } else if (btns) {
                if (btns->numFrames() > 2 && btns->decodeFrame(2, f)) video_.blitFrame(f, 1, 177, 0, 7);
                if (btns->numFrames() > 4 && btns->decodeFrame(4, f)) video_.blitFrame(f, 93, 177, 0, 7);
                if (btns->numFrames() > 8 && btns->decodeFrame(8, f)) video_.blitFrame(f, 185, 177, 0, 7);
            }
        }
    }
    renderCursor();
}

void Game::renderHud() {
    D3GRFrame f;
    // Exact ANVIL.EXE 0x33ec0 first-person weapon swing animation (RES.006[10..33]) over the 3D viewport
    if (swingActive_) {
        if (const D3GR* wgr = renderer_.getD3GR(swingResId_)) {
            D3GRFrame wf;
            uint16_t fi = std::min<uint16_t>(swingFrame_, static_cast<uint16_t>(std::max<int>(0, static_cast<int>(wgr->numFrames()) - 1)));
            if (wgr->decodeFrame(fi, wf) && !wf.pixels.empty()) {
                const D3GRPalette* palOv = wgr->palette().present ? &wgr->palette() : nullptr;
                video_.blitFrameScaled(wf, 0, 0, 0x10000, 0x10000, 0, 7, palOv);
            }
        }
    }
    if (hurtFlashMs_ > 0) {
        video_.drawRect(0, 0, Video::SCREEN_W, Video::SCREEN_H, 130);
        video_.drawRect(1, 1, Video::SCREEN_W - 2, Video::SCREEN_H - 2, 130);
    }

    // Translucent hand-box interiors (darken dungeon pixels beneath hand boxes via shadeTable(4), matching DOSBox 08_check.png!)
    const bool showHands   = (optFlags_ & 0x08u) != 0;
    const bool showSpells  = (optFlags_ & 0x10u) != 0;
    const bool showAutomap = (optFlags_ & 0x20u) != 0;
    const uint8_t* darkLut = video_.shadeTable(4);
    uint8_t* fb = video_.fb();
    for (int y = 45; y <= 63; ++y) {
        if (showHands)  for (int x = 278; x <= 296; ++x) fb[y * Video::SCREEN_W + x] = darkLut[fb[y * Video::SCREEN_W + x]];
        if (showSpells) for (int x = 299; x <= 318; ++x) fb[y * Video::SCREEN_W + x] = darkLut[fb[y * Video::SCREEN_W + x]];
    }
    if (const D3GR* hudGr = renderer_.getD3GR(makeResId(1, 77))) {
        if (hudGr->decodeFrame(0, f)) video_.blitFrame(f, 0, 0, 0, 7);  // Portrait gold frame (277,1)
        if ((showHands || showSpells) && hudGr->numFrames() > 23 && hudGr->decodeFrame(23, f)) video_.blitFrame(f, 0, 0, 0, 7);
        if (showAutomap && hudGr->decodeFrame(2, f)) video_.blitFrame(f, 0, 0, 0, 7);  // Minimap parchment (280,164)
    }

    // Authentic 40x32 hero portrait: RES.001[86..90] healthy, RES.001[131..135] wounded (< 50% HP)
    uint16_t portBase = (player_.hp * 2 < player_.maxHp) ? 131 : 86;
    if (const D3GR* port = renderer_.getD3GR(makeResId(1, static_cast<uint16_t>(portBase + std::clamp(player_.heroIndex, 0, 4))))) {
        if (port->decodeFrame(0, f) && !f.pixels.empty()) {
            video_.blitFrame(f, 278, 2, 0, 7);
        }
    }

    // Authentic RES.001[25] palette color indices
    static constexpr uint8_t COL_RED   = 130; // hurt flash
    static constexpr uint8_t COL_BLUE  = 105; // NPC marker

    // Authentic gradient HP & SP bar sprites from RES.001[77] frames 3 & 4 (off=(278,36) & (278,40)),
    // clipped horizontally by current/max ratio (exact ANVIL.EXE 0x15e6a..0x15eac!)
    int hpW = (player_.maxHp > 0) ? (player_.hp * 40) / player_.maxHp : 0;
    int spW = (player_.maxSp > 0) ? (player_.sp * 40) / player_.maxSp : 0;
    if (const D3GR* hudGr = renderer_.getD3GR(makeResId(1, 77))) {
        if (hpW > 0 && hudGr->numFrames() > 3 && hudGr->decodeFrame(3, f)) {
            video_.setClip(278, 36, 278 + hpW, 40);
            video_.blitFrame(f, 0, 0, 0, 7);
            video_.resetClip();
        }
        if (spW > 0 && hudGr->numFrames() > 4 && hudGr->decodeFrame(4, f)) {
            video_.setClip(278, 40, 278 + spW, 44);
            video_.blitFrame(f, 0, 0, 0, 7);
            video_.resetClip();
        }
    }

    // Draw equipped weapon icon inside left-hand gold box (278, 45, 18x18) — exact ANVIL.EXE 0x16a48: RES.006[0x0022 + itemId]
    if (showHands && player_.equippedWeapon >= 0) {
        if (const D3GR* wgr = renderer_.getD3GR(makeResId(6, static_cast<uint16_t>(0x0022 + player_.equippedWeapon)))) {
            D3GRFrame wf;
            if (wgr->decodeFrame(0, wf) && !wf.pixels.empty()) {
                video_.setClip(278, 45, 296, 63);
                video_.blitFrame(wf, 278, 45, 0, 7);
                video_.resetClip();
            }
        }
    }

    // Draw active spell crystal orb inside right-hand gold box (299, 45, 19x18) when a spell is selected
    if (showSpells && player_.selectedSpellBookIdx >= 0 && player_.selectedSpellBookIdx < 24 &&
        player_.knownSpells[player_.selectedSpellBookIdx]) {
        if (const D3GR* sgr = renderer_.getD3GR(makeResId(5, RpgTables::SPELL_PREVIEW_RES005[player_.selectedSpellBookIdx]))) {
            D3GRFrame sf;
            uint16_t sfi = static_cast<uint16_t>((sysGetTicksMs() / 120) % std::max<uint16_t>(1, sgr->numFrames()));
            if (sgr->decodeFrame(sfi, sf) && !sf.pixels.empty()) {
                int32_t div = (sf.width > 18 || sf.height > 18)
                                  ? static_cast<int32_t>((static_cast<int64_t>(std::max(sf.width, sf.height)) << 16) / 16)
                                  : 0x10000;
                int sw = static_cast<int>((static_cast<int64_t>(sf.width) << 16) / div);
                int sh = static_cast<int>((static_cast<int64_t>(sf.height) << 16) / div);
                int ox = static_cast<int>((static_cast<int64_t>(sf.xOffset) << 16) / div);
                int oy = static_cast<int>((static_cast<int64_t>(sf.yOffset) << 16) / div);
                const D3GRPalette* palOv = sgr->palette().present ? &sgr->palette() : nullptr;
                video_.setClip(299, 45, 318, 63);
                video_.blitFrameScaled(sf, 308 - sw / 2 - ox, 54 - sh / 2 - oy, div, div, 0, 7, palOv);
                video_.resetClip();
            }
        }
    }

    // Exact ANVIL.EXE 0x15e13..0x15e28 & 0x16d62..0x16da4 compass (RES.001[77] frames 6+dir stationary, frame 5 mid-turn)
    if (const D3GR* hudGr = renderer_.getD3GR(makeResId(1, 77))) {
        uint16_t cf = static_cast<uint16_t>(6 + (player_.dir & 3));
        if (turning_ && turnStepIdx_ == 1) cf = 5;
        if (cf < hudGr->numFrames() && hudGr->decodeFrame(cf, f) && !f.pixels.empty()) {
            video_.blitFrame(f, 0, 0, 0, 7);
        }
    }

    // Exact ANVIL.EXE 0x2aa08 & 0x23dc7 minimap inside bottom-right parchment (6x6 tiles, 7x7 grid clipped to inner parchment!)
    if (showAutomap) {
        const int mapX0 = 281, mapY0 = 165;
        video_.setClip(mapX0 + 1, mapY0 + 1, mapX0 + 36, mapY0 + 32);
        for (int dy = -3; dy <= 3; ++dy) {
            for (int dx = -3; dx <= 3; ++dx) {
                int mx = (player_.x + dx) & 63;
                int my = (player_.y + dy) & 63;
                if ((level_.flagsAt(mx, my) & 0x01) == 0) continue;
                uint8_t c = level_.cell(mx, my);
                int sx = mapX0 + 15 + dx * 6;
                int sy = mapY0 + 13 + dy * 6;
                bool isFloor = (c == 0xFF || c == 0x02);
                if (isFloor) video_.fillRect(sx, sy, 6, 6, 38);
                uint16_t cur = level_.headAt(mx, my);
                while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
                    const auto& t = level_.things[cur];
                    if (t.type == Thing::TYPE_ARCH || t.type == Thing::TYPE_DOOR) video_.fillRect(sx + 1, sy + 2, 4, 2, 1);
                    else if (t.type == Thing::TYPE_ITEM || t.type == Thing::TYPE_PROP || t.type == Thing::TYPE_CONTAINER) video_.fillRect(sx + 1, sy + 1, 3, 3, 192);
                    else if (t.type == Thing::TYPE_MONSTER && t.state == 0) video_.fillRect(sx + 1, sy + 1, 3, 3, 121);
                    else if (t.type == Thing::TYPE_NPC) video_.fillRect(sx + 1, sy + 1, 3, 3, COL_BLUE);
                    cur = t.next;
                }
            }
        }
        if (const D3GR* sheet = renderer_.getD3GR(makeResId(1, 62))) {
            uint16_t af = static_cast<uint16_t>(26 + (player_.dir & 3));
            if (af < sheet->numFrames() && sheet->decodeFrame(af, f)) {
                video_.blitFrame(f, mapX0 + 15 - f.xOffset, mapY0 + 13 - f.yOffset, 0, 7);
            }
        }
        video_.resetClip();
    }

    if (toastTimerMs_ > 0 && !log_.empty()) {
        video_.drawText(fontSmall_, 7, 189, log_.back(), 0);
        video_.drawText(fontSmall_, 6, 188, log_.back(), 7);
    }
    if (hurtFlashMs_ > 0) {
        video_.drawRect(0, 0, 320, 200, COL_RED);
        video_.drawRect(1, 1, 318, 198, COL_RED);
    }
}

void Game::renderMiniViewport(int dstX, int dstY, int dstW, int dstH) {
    // Capture a miniature copy of the 3D dungeon view without leaking 24-bit NPC/monster overlays!
    // Uses the level's actual tileset palette for accurate colors (or grayscale for the 42x24 return box).
    uint8_t savedFb[Video::SCREEN_W * Video::SCREEN_H];
    std::memcpy(savedFb, video_.fb(), sizeof(savedFb));
    std::vector<uint32_t> savedRgb;
    bool hadRgb = video_.hasRgbOverlay();
    if (hadRgb) {
        savedRgb.assign(video_.rgbOverlay(), video_.rgbOverlay() + Video::SCREEN_W * Video::SCREEN_H);
    }

    video_.clearRgbOverlay();
    renderer_.renderView(level_, player_.x, player_.y, player_.dir, 0);

    uint8_t viewFb[Video::SCREEN_W * Video::SCREEN_H];
    std::memcpy(viewFb, video_.fb(), sizeof(viewFb));
    std::vector<uint32_t> viewRgb;
    bool viewHasRgb = video_.hasRgbOverlay();
    if (viewHasRgb) {
        viewRgb.assign(video_.rgbOverlay(), video_.rgbOverlay() + Video::SCREEN_W * Video::SCREEN_H);
    }

    // Restore original framebuffer & rgbOverlay
    std::memcpy(video_.fb(), savedFb, sizeof(savedFb));
    video_.clearRgbOverlay();
    if (hadRgb) {
        std::memcpy(video_.rgbOverlay(), savedRgb.data(), savedRgb.size() * sizeof(uint32_t));
        video_.setHasRgbOverlay(true);
    }

    // Build 256-entry RGB palette from the current dungeon tileset (or current video palette as fallback)
    uint8_t pal[256 * 3];
    std::memcpy(pal, video_.palette(), sizeof(pal));
    if (const D3GR* wgr = renderer_.getD3GR(level_.tilesetBaseRes())) {
        if (wgr->palette().present) {
            const auto& p = wgr->palette();
            for (int i = 0; i < p.count && (p.startIndex + i) < 256; ++i) {
                pal[(p.startIndex + i) * 3 + 0] = p.rgb[i * 3 + 0];
                pal[(p.startIndex + i) * 3 + 1] = p.rgb[i * 3 + 1];
                pal[(p.startIndex + i) * 3 + 2] = p.rgb[i * 3 + 2];
            }
        }
    }

    bool useGrayscale = (dstW <= 64); // 42x24 top-right return box is grayscale; 160x96 Save/Load preview is full color!
    for (int y = 0; y < dstH; ++y) {
        int sy = (y * Video::SCREEN_H) / dstH;
        for (int x = 0; x < dstW; ++x) {
            int sx = (x * Video::SCREEN_W) / dstW;
            int sidx = sy * Video::SCREEN_W + sx;
            uint8_t r, g, b;
            if (viewHasRgb && viewRgb[sidx] != 0) {
                uint32_t px = viewRgb[sidx];
                r = static_cast<uint8_t>((px >> 16) & 0xFFu);
                g = static_cast<uint8_t>((px >> 8) & 0xFFu);
                b = static_cast<uint8_t>(px & 0xFFu);
            } else {
                uint8_t ci = viewFb[sidx];
                r = static_cast<uint8_t>((pal[ci * 3 + 0] << 2) | (pal[ci * 3 + 0] >> 4));
                g = static_cast<uint8_t>((pal[ci * 3 + 1] << 2) | (pal[ci * 3 + 1] >> 4));
                b = static_cast<uint8_t>((pal[ci * 3 + 2] << 2) | (pal[ci * 3 + 2] >> 4));
            }
            if (useGrayscale) {
                uint8_t lum = static_cast<uint8_t>((r * 30 + g * 59 + b * 11) / 100);
                r = g = b = lum;
            }
            uint32_t rgba = 0xFF000000u | (static_cast<uint32_t>(r) << 16) |
                            (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
            video_.setRgbPixel(dstX + x, dstY + y, rgba);
        }
    }
}

void Game::renderInventory() {
    // Authentic Character/Inventory Screen (RES.001[62] frame 0 + hero paperdoll RES.001[63..67], matching DOSBox 12_inventory.png!)
    if (const D3GR* uiPal = renderer_.getD3GR(makeResId(1, 25))) {
        if (uiPal->palette().present) video_.setPaletteFromD3GR(*uiPal);
    }
    D3GRFrame f;
    if (const D3GR* sheet = renderer_.getD3GR(makeResId(1, 62))) {
        if (sheet->palette().present) video_.setPaletteFromD3GR(*sheet);
        if (sheet->decodeFrame(0, f)) video_.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
    }
    // Full-body hero paperdoll on left panel (RES.001[63..67], off=(0,51))
    int h = std::clamp(player_.heroIndex, 0, 4);
    if (const D3GR* doll = renderer_.getD3GR(makeResId(1, static_cast<uint16_t>(63 + h)))) {
        if (doll->decodeFrame(0, f)) video_.blitFrame(f, 0, 0, 0, 7);
    }
    // Hero portrait at top-left (6, 6): RES.001[86..90] healthy, RES.001[131..135] wounded
    uint16_t invPortBase = (player_.hp * 2 < player_.maxHp) ? 131 : 86;
    if (const D3GR* port = renderer_.getD3GR(makeResId(1, static_cast<uint16_t>(invPortBase + h)))) {
        if (port->decodeFrame(0, f)) video_.blitFrame(f, 6, 6, 0, 7);
    }
    const std::string& heroNm = player_.name.empty() ? std::string(HERO_NAMES[h]) : player_.name;
    video_.drawText(fontGold_, 82 - video_.measureText(fontGold_, heroNm) / 2, 7, heroNm, 7);
    // Exact ANVIL.EXE 0x23c3f..0x23ccd mouse-tracking purple eye (RES.001[76] frames 0..8 at (54, 20))
    if (const D3GR* eye = renderer_.getD3GR(makeResId(1, 76))) {
        int ec = (mouseX_ < 57) ? 0 : ((mouseX_ > 76) ? 2 : 1);
        int er = (mouseY_ < 29) ? 0 : ((mouseY_ > 41) ? 2 : 1);
        uint16_t ef = static_cast<uint16_t>(er * 3 + ec);
        if (ef < eye->numFrames() && eye->decodeFrame(ef, f)) video_.blitFrame(f, 54, 20, 0, 7);
    }
    // Exact RES.001[62] frames 1 & 2 gradient HP & SP bars (off=(7,42) and (7,47), matching DOSBox 12_inventory.png!)
    int hpW = (player_.maxHp > 0) ? (player_.hp * 40) / player_.maxHp : 0;
    int spW = (player_.maxSp > 0) ? (player_.sp * 40) / player_.maxSp : 0;
    if (const D3GR* sheet = renderer_.getD3GR(makeResId(1, 62))) {
        if (hpW > 0 && sheet->numFrames() > 1 && sheet->decodeFrame(1, f)) {
            video_.setClip(7, 42, 7 + hpW, 46);
            video_.blitFrame(f, 0, 0, 0, 7);
            video_.resetClip();
        }
        if (spW > 0 && sheet->numFrames() > 2 && sheet->decodeFrame(2, f)) {
            video_.setClip(7, 47, 7 + spW, 51);
            video_.blitFrame(f, 0, 0, 0, 7);
            video_.resetClip();
        }
    }

    // Draw inventory items cleanly inside the central red grid (x=126..240, y=18..116)
    int col = 0, row = 0;
    D3GRFrame icon;
    for (uint16_t itemId : player_.inventory) {
        int ix = 128 + col * 28;
        int iy = 20 + row * 28;
        if (const D3GR* gr = renderer_.getD3GR(makeResId(6, static_cast<uint16_t>(0x011D + itemId)))) {
            if (gr->decodeFrame(0, icon) && !icon.pixels.empty()) {
                int32_t div = (icon.width > 22 || icon.height > 22)
                                  ? static_cast<int32_t>((static_cast<int64_t>(std::max(icon.width, icon.height)) << 16) / 22)
                                  : 0x10000;
                int sw = static_cast<int>((static_cast<int64_t>(icon.width) << 16) / div);
                int sh = static_cast<int>((static_cast<int64_t>(icon.height) << 16) / div);
                int ox = static_cast<int>((static_cast<int64_t>(icon.xOffset) << 16) / div);
                int oy = static_cast<int>((static_cast<int64_t>(icon.yOffset) << 16) / div);
                video_.blitFrameScaled(icon, ix + (24 - sw) / 2 - ox, iy + (24 - sh) / 2 - oy, div, div, 0, 7);
            }
        }
        if (++col >= 4) { col = 0; if (++row >= 3) break; }
    }

    // Draw equipped armor & weapon icons on the hero paperdoll (ANVIL.EXE RES.001[204] id=8)
    auto drawPaperdollItem = [&](int16_t itemId, int cx, int cy) {
        if (itemId < 0) return;
        if (const D3GR* gr = renderer_.getD3GR(makeResId(6, static_cast<uint16_t>(0x011D + itemId)))) {
            D3GRFrame eq;
            if (gr->decodeFrame(0, eq) && !eq.pixels.empty()) {
                int32_t div = (eq.width > 28 || eq.height > 28)
                                  ? static_cast<int32_t>((static_cast<int64_t>(std::max(eq.width, eq.height)) << 16) / 28)
                                  : 0x10000;
                int sw = static_cast<int>((static_cast<int64_t>(eq.width) << 16) / div);
                int sh = static_cast<int>((static_cast<int64_t>(eq.height) << 16) / div);
                int ox = static_cast<int>((static_cast<int64_t>(eq.xOffset) << 16) / div);
                int oy = static_cast<int>((static_cast<int64_t>(eq.yOffset) << 16) / div);
                video_.blitFrameScaled(eq, cx - sw / 2 - ox, cy - sh / 2 - oy, div, div, 0, 7);
            }
        }
    };
    drawPaperdollItem(player_.equippedArmor, 58, 112);
    drawPaperdollItem(player_.equippedWeapon, 88, 134);
    drawPaperdollItem(player_.equippedAmulet, 58, 72);

    // Draw open Container / Pouch contents in right-hand pane (254,33)-(313,112) (ANVIL.EXE RES.001[204] id=7)
    if (openContainerId_ >= 0) {
        video_.fillRect(254, 33, 60, 80, 1);
        const auto& cont = player_.containerContents[static_cast<uint16_t>(openContainerId_)];
        for (size_t ci = 0; ci < cont.size() && ci < 6; ++ci) {
            int cx = 256 + static_cast<int>(ci % 2) * 29;
            int cy = 34 + static_cast<int>(ci / 2) * 26;
            if (const D3GR* gr = renderer_.getD3GR(makeResId(6, static_cast<uint16_t>(0x011D + cont[ci])))) {
                if (gr->decodeFrame(0, icon) && !icon.pixels.empty()) {
                    int32_t div = (icon.width > 22 || icon.height > 22)
                                      ? static_cast<int32_t>((static_cast<int64_t>(std::max(icon.width, icon.height)) << 16) / 22)
                                      : 0x10000;
                    int sw = static_cast<int>((static_cast<int64_t>(icon.width) << 16) / div);
                    int sh = static_cast<int>((static_cast<int64_t>(icon.height) << 16) / div);
                    int ox = static_cast<int>((static_cast<int64_t>(icon.xOffset) << 16) / div);
                    int oy = static_cast<int>((static_cast<int64_t>(icon.yOffset) << 16) / div);
                    video_.blitFrameScaled(icon, cx + (24 - sw) / 2 - ox, cy + (24 - sh) / 2 - oy, div, div, 0, 7);
                }
            }
        }
    }

    // Parchment info/hover bar (x=124..316, y=120, ANVIL.EXE 0x23d1f)
    std::string barTxt;
    if (mouseX_ >= 126 && mouseX_ < 242 && mouseY_ >= 18 && mouseY_ < 116) {
        int hc = (mouseX_ - 126) / 28;
        int hr = (mouseY_ - 18) / 28;
        size_t hIdx = static_cast<size_t>(hr * 4 + hc);
        if (hIdx < player_.inventory.size()) {
            uint16_t hid = player_.inventory[hIdx];
            int wt = (hid < 250) ? RpgTables::ITEM_WEIGHT[hid] : 1;
            barTxt = itemName(hid) + " (" + std::to_string(wt) + " Kg)";
        }
    } else if (openContainerId_ >= 0 && mouseX_ >= 254 && mouseX_ <= 313 && mouseY_ >= 33 && mouseY_ <= 112) {
        const auto& cont = player_.containerContents[static_cast<uint16_t>(openContainerId_)];
        int hc = std::clamp((mouseX_ - 254) / 29, 0, 1);
        int hr = std::clamp((mouseY_ - 33) / 26, 0, 2);
        size_t cidx = static_cast<size_t>(hr * 2 + hc);
        if (cidx < cont.size()) {
            uint16_t hid = cont[cidx];
            int wt = (hid < 250) ? RpgTables::ITEM_WEIGHT[hid] : 1;
            barTxt = itemName(hid) + " (" + std::to_string(wt) + " Kg)";
        } else {
            barTxt = itemName(static_cast<uint16_t>(openContainerId_)) + " (" + std::to_string(cont.size()) + "/6)";
        }
    }
    if (barTxt.empty() && heldItem_ >= 0) {
        uint16_t hid = static_cast<uint16_t>(heldItem_);
        int wt = (hid < 250) ? RpgTables::ITEM_WEIGHT[hid] : 1;
        barTxt = itemName(hid) + " (" + std::to_string(wt) + " Kg)";
    }
    if (barTxt.empty()) barTxt = invInfoText_;
    if (barTxt.empty()) {
        // Exact ANVIL.EXE 0x23537..0x2361f & obj2.bin @ 0x610b8/0x610d4 exertion warning
        int pen = exertionPenalty();
        if (pen > 0) {
            barTxt = "Weak from exertion: -" + std::to_string(pen) + " Agi, -" + std::to_string(pen) + " Str";
        }
    }
    if (!barTxt.empty()) {
        video_.drawText(fontSmall_, 220 - video_.measureText(fontSmall_, barTxt) / 2, 121, barTxt, 7);
    }

    // Highlight active category tab (RES.001[62] frames 7..11) and draw selected tab panel
    if (const D3GR* sheet = renderer_.getD3GR(makeResId(1, 62))) {
        int hiTab = 7 + std::clamp(invTab_, 0, 4);
        if (hiTab < sheet->numFrames() && sheet->decodeFrame(static_cast<uint16_t>(hiTab), f)) {
            video_.blitFrame(f, 0, 0, 0, 7);
        }
    }
    const D3GR* orbGr = renderer_.getD3GR(makeResId(1, 34));
    D3GRFrame orbF;
    bool hasOrb = (orbGr && orbGr->decodeFrame(0, orbF));
    auto drawStatPips = [&](int y, const char* lbl, int val) {
        video_.drawText(fontSmall_, 126, y, lbl, 7);
        for (int p = 0; p < std::min(val, 10); ++p) {
            // Exact ANVIL.EXE 0x22955: x = 160 (0xa0) + p * 7 (matching DOSBox 12_inventory.png!)
            if (hasOrb) video_.blitFrame(orbF, 160 + p * 7, y - 1, 0, 7);
            else video_.fillRect(160 + p * 7, y + 1, 6, 6, 60);
        }
    };
    if (invTab_ == 0) {
        drawStatPips(156, "Strength", effectiveStrength());
        drawStatPips(166, "Stamina",  effectiveStamina());
        drawStatPips(176, "Agility",  effectiveAgility());
        drawStatPips(186, "Power",    effectivePower());
    } else if (invTab_ == 1) {
        drawStatPips(156, "Slashing",  player_.weaponSkills[0]);
        drawStatPips(166, "Ranged",    player_.weaponSkills[1]);
        drawStatPips(176, "Hacking",   player_.weaponSkills[2]);
        drawStatPips(186, "Thrusting", player_.weaponSkills[3]);
    } else if (invTab_ == 2) {
        std::string wpn = (player_.equippedWeapon >= 0) ? itemName(static_cast<uint16_t>(player_.equippedWeapon)) : "None";
        std::string arm = (player_.equippedArmor  >= 0) ? itemName(static_cast<uint16_t>(player_.equippedArmor))  : "None";
        video_.drawText(fontSmall_, 126, 154, "AC: " + std::to_string(effectiveAC()), 7);
        video_.drawText(fontSmall_, 126, 166, "Wpn: " + wpn.substr(0, 18), 7);
        video_.drawText(fontSmall_, 126, 178, "Arm: " + arm.substr(0, 18), 7);
    } else if (invTab_ == 3) {
        // Exact ANVIL.EXE 0x232e0..0x23510 Active Magics tab (RES.000[0x024A] = "No active magics")
        int y = 154;
        auto addBuffLine = [&](uint32_t ms, const char* lbl) {
            if (ms > 0 && y <= 186) {
                video_.drawText(fontSmall_, 126, y, lbl, 7);
                y += 8;
            }
        };
        addBuffLine(player_.graniteWardMs,  "Granite Ward");
        addBuffLine(player_.fireHavenMs,    "Fire Haven");
        addBuffLine(player_.reflectionsMs,  "Reflections");
        addBuffLine(player_.strengthBuffMs, "Strength (+4)");
        addBuffLine(player_.staminaBuffMs,  "Stamina (+4)");
        addBuffLine(player_.agilityBuffMs,  "Agility (+4)");
        addBuffLine(player_.rageBuffMs,     "Rage of Heroes");
        addBuffLine(player_.shadowCloakMs,  "Cloak of Shadow");
        addBuffLine(player_.soulLinkMs,     "Soul Link");
        if (y == 154) {
            std::string noMag = res_.getString(0x024A);
            video_.drawText(fontSmall_, 126, 162, noMag.empty() ? "No active magics" : noMag, 7);
        }
    } else if (invTab_ == 4) {
        char stBuf[48];
        std::snprintf(stBuf, sizeof(stBuf), "HP: %d/%d  SP: %d/%d", player_.hp, player_.maxHp, player_.sp, player_.maxSp);
        video_.drawText(fontSmall_, 126, 158, stBuf, 7);
        video_.drawText(fontSmall_, 126, 172, player_.poisoned ? "You are poisoned" : "No afflictions", 7);
    } else {
        char wtBuf[48];
        std::snprintf(wtBuf, sizeof(wtBuf), "Weight: %d / %d Kg", totalCarryWeight(), effectiveStrength() * 10);
        video_.drawText(fontSmall_, 126, 164, wtBuf, 7);
    }

    // Top-right grayscale dungeon mini-viewport (x=276..317, y=2..26, matching DOSBox 12_inventory.png!)
    renderMiniViewport(276, 2, 42, 24);

    // Exact ANVIL.EXE 0x2aa08 & 0x23dc7 live 6x6 minimap inside bottom-right box (279..317, 164..197, matching DOSBox 12_inventory.png!)
    {
        const int mapX0 = 280, mapY0 = 164;
        video_.setClip(mapX0 + 1, mapY0 + 1, mapX0 + 36, mapY0 + 32);
        for (int dy = -3; dy <= 3; ++dy) {
            for (int dx = -3; dx <= 3; ++dx) {
                int mx = (player_.x + dx) & 63;
                int my = (player_.y + dy) & 63;
                if ((level_.flagsAt(mx, my) & 0x01) == 0) continue;
                uint8_t c = level_.cell(mx, my);
                int sx = mapX0 + 15 + dx * 6;
                int sy = mapY0 + 13 + dy * 6;
                bool isFloor = (c == 0xFF || c == 0x02);
                if (isFloor) video_.fillRect(sx, sy, 6, 6, 38);
                uint16_t cur = level_.headAt(mx, my);
                while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
                    const auto& t = level_.things[cur];
                    if (t.type == Thing::TYPE_ARCH || t.type == Thing::TYPE_DOOR) video_.fillRect(sx + 1, sy + 2, 4, 2, 1);
                    else if (t.type == Thing::TYPE_ITEM || t.type == Thing::TYPE_PROP || t.type == Thing::TYPE_CONTAINER) video_.fillRect(sx + 1, sy + 1, 3, 3, 192);
                    else if (t.type == Thing::TYPE_MONSTER && t.state == 0) video_.fillRect(sx + 1, sy + 1, 3, 3, 121);
                    else if (t.type == Thing::TYPE_NPC) video_.fillRect(sx + 1, sy + 1, 3, 3, 105);
                    cur = t.next;
                }
            }
        }
        if (const D3GR* sheet = renderer_.getD3GR(makeResId(1, 62))) {
            uint16_t af = static_cast<uint16_t>(26 + (player_.dir & 3));
            if (af < sheet->numFrames() && sheet->decodeFrame(af, f)) {
                video_.blitFrame(f, mapX0 + 15 - f.xOffset, mapY0 + 13 - f.yOffset, 0, 7);
            }
        }
        video_.resetClip();
    }
}

void Game::renderJournal() {
    // Exact ANVIL.EXE 0x31920..0x31aff Journal screen:
    // RES.001[82] full-screen book (f0) + RES.001[3] handwritten font, single page x=57..197, y=28..178, step 10, page# at (190,167)
    if (const D3GR* book = renderer_.getD3GR(makeResId(1, 82))) {
        if (book->palette().present) video_.setPaletteFromD3GR(*book);
        D3GRFrame f;
        if (book->decodeFrame(0, f)) video_.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
    }
    const D3GR& jf = (fontJournal_.numFrames() > 0) ? fontJournal_ : fontSmall_;
    int totalPages = static_cast<int>(player_.journal.size());
    if (totalPages > 0) journalPage_ = std::clamp(journalPage_, 0, totalPages - 1);
    else journalPage_ = 0;

    // Page number at exact ANVIL.EXE 0x31939: x = 190 (0xbe), y = 167 (0xa7)
    video_.drawText(jf, 190, 167, std::to_string(journalPage_ + 1), 7);

    std::string text;
    if (totalPages == 0) {
        text = "No journal entries yet.";
    } else {
        text = res_.getString(static_cast<uint16_t>(0x02A7 + player_.journal[journalPage_]));
    }

    // Word-wrap across x = 57 (0x39) .. 197 (0xc5) (140 px wide), y = 28 (0x1c) .. 178 (0xb2), step 10 (0x0a)
    int y = 28;
    std::string line, word;
    auto flushWord = [&]() {
        if (word.empty()) return;
        std::string cand = line.empty() ? word : (line + " " + word);
        if (video_.measureText(jf, cand) > 140 && !line.empty()) {
            if (y < 178) video_.drawText(jf, 57, y, line, 7);
            y += 10;
            line = word;
        } else {
            line = cand;
        }
        word.clear();
    };
    for (char c : text) {
        if (c == '@' || c == '\n') {
            flushWord();
            if (!line.empty() && y < 178) video_.drawText(jf, 57, y, line, 7);
            y += 10;
            line.clear();
        } else if (c == ' ') {
            flushWord();
        } else {
            word.push_back(c);
        }
    }
    flushWord();
    if (!line.empty() && y < 178) video_.drawText(jf, 57, y, line, 7);
}

void Game::renderSpellbook() {
    // Exact ANVIL.EXE 0x31e6c..0x320ee Spellbook screen:
    // RES.001[84] tome background, RES.001[222] rune/parchment overlay, RES.001[224] description font (x=57..197, y=28..178)
    D3GRFrame f;
    if (const D3GR* tome = renderer_.getD3GR(makeResId(1, 84))) {
        if (tome->palette().present) video_.setPaletteFromD3GR(*tome);
        if (tome->decodeFrame(0, f)) video_.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
    }
    int bIdx = std::clamp(player_.selectedSpellBookIdx, 0, 23);
    int spellId = RpgTables::BOOK_TO_SPELL[bIdx];
    if (const D3GR* rune = renderer_.getD3GR(makeResId(1, 222))) {
        uint16_t rf = static_cast<uint16_t>(bIdx < rune->numFrames() ? bIdx : 0);
        if (rune->decodeFrame(rf, f)) video_.blitFrame(f, 0, 0, 0, 7);
    }
    // Exact ANVIL.EXE 0x31fa8..0x31fe9: gold preview box (RES.001[77] f18) + animated RES.005 spell preview at (288, 1)
    if (const D3GR* hudGr = renderer_.getD3GR(makeResId(1, 77))) {
        if (hudGr->numFrames() > 18 && hudGr->decodeFrame(18, f)) {
            video_.blitFrame(f, 9, -65, 0, 7);
        }
    }
    if (const D3GR* prev = renderer_.getD3GR(makeResId(5, RpgTables::SPELL_PREVIEW_RES005[bIdx]))) {
        uint16_t pf = static_cast<uint16_t>((sysGetTicksMs() / 100) % std::max<uint16_t>(1, prev->numFrames()));
        if (prev->decodeFrame(pf, f) && !f.pixels.empty()) {
            const D3GRPalette* palOv = prev->palette().present ? &prev->palette() : nullptr;
            video_.blitFrameScaled(f, 288, 1, 0x10000, 0x10000, 0, 7, palOv);
        }
    }
    // SP cost at (288, 19) in RES.001[2] (0x31e83..0x31eba)
    char spBuf[24];
    std::snprintf(spBuf, sizeof(spBuf), "SP:%d", RpgTables::SPELL_SP_COST[spellId]);
    video_.drawText(fontSmall_, 286, 19, spBuf, 7);

    // Spell description RES.000[0x28D + bIdx] word-wrapped in x = 57..197, y = 28..178, step 10 (0x31ebf..0x31f64)
    const D3GR& sf = (fontSpellbook_.numFrames() > 0) ? fontSpellbook_ : (fontJournal_.numFrames() > 0 ? fontJournal_ : fontSmall_);
    std::string desc = res_.getString(static_cast<uint16_t>(0x028D + bIdx));
    int y = 28;
    std::string line, word;
    auto flushW = [&]() {
        if (word.empty()) return;
        std::string cand = line.empty() ? word : (line + " " + word);
        if (video_.measureText(sf, cand) > 140 && !line.empty()) {
            if (y < 178) video_.drawText(sf, 57, y, line, 7);
            y += 10;
            line = word;
        } else {
            line = cand;
        }
        word.clear();
    };
    for (char c : desc) {
        if (c == '@' || c == '\n') {
            flushW();
            if (!line.empty() && y < 178) video_.drawText(sf, 57, y, line, 7);
            y += 10;
            line.clear();
        } else if (c == ' ') {
            flushW();
        } else {
            word.push_back(c);
        }
    }
    flushW();
    if (!line.empty() && y < 178) video_.drawText(sf, 57, y, line, 7);
}

void Game::applyOptionsAudio() {
    float master = static_cast<float>(optVolume_) / 80.0f;
    float sfxRatio = std::clamp(1.0f + static_cast<float>(optBalance_) / 40.0f, 0.2f, 1.5f);
    float musRatio = std::clamp(1.0f - static_cast<float>(optBalance_) / 40.0f, 0.2f, 1.5f);
    audio_.setSfxVolume(std::clamp(master * sfxRatio, 0.0f, 1.5f));
    audio_.setMusicVolume(std::clamp(master * musRatio, 0.0f, 1.5f));
    audio_.setMuted(optVolume_ <= 0);
}

void Game::renderOptions() {
    // Exact ANVIL.EXE 0x3b630..0x3ba58 Options screen:
    // RES.001[201] (0x800100c9) full-screen panel (f0) + base overlay (f4) + checkboxes (f1) + sliders (f2) + live mini-viewport & minimap
    video_.clearRgbOverlay();
    D3GRFrame f;
    const D3GR* optGr = renderer_.getD3GR(makeResId(1, 201));
    if (optGr) {
        if (optGr->palette().present) video_.setPaletteFromD3GR(*optGr);
        else if (const D3GR* uiPal = renderer_.getD3GR(makeResId(1, 25))) {
            if (uiPal->palette().present) video_.setPaletteFromD3GR(*uiPal);
        }
        if (optGr->decodeFrame(0, f)) video_.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
        if (optGr->numFrames() > 4 && optGr->decodeFrame(4, f)) video_.blitFrame(f, 0, 0, 0, 7);
    }

    // Top-right grayscale dungeon mini-viewport (ANVIL.EXE 0x3b640..0x3b71e: x=277 (0x115), y=2)
    renderMiniViewport(277, 2, 42, 24);

    // Bottom-right live 6x6 minimap (ANVIL.EXE 0x3b723..0x3b756: x=280 (0x118), y=163 (0xa3) + RES.001[201] f8..11 arrow)
    {
        const int mapX0 = 280, mapY0 = 163;
        video_.setClip(mapX0 + 1, mapY0 + 1, mapX0 + 36, mapY0 + 32);
        for (int dy = -3; dy <= 3; ++dy) {
            for (int dx = -3; dx <= 3; ++dx) {
                int mx = (player_.x + dx) & 63;
                int my = (player_.y + dy) & 63;
                if ((level_.flagsAt(mx, my) & 0x01) == 0) continue;
                uint8_t c = level_.cell(mx, my);
                int sx = mapX0 + 15 + dx * 6;
                int sy = mapY0 + 13 + dy * 6;
                bool isFloor = (c == 0xFF || c == 0x02);
                if (isFloor) video_.fillRect(sx, sy, 6, 6, 38);
            }
        }
        if (optGr) {
            uint16_t af = static_cast<uint16_t>(8 + (player_.dir & 3));
            if (af < optGr->numFrames() && optGr->decodeFrame(af, f)) {
                video_.blitFrame(f, mapX0 + 15 - f.xOffset, mapY0 + 15 - f.yOffset, 0, 7);
            }
        }
        video_.resetClip();
    }

    if (optGr) {
        // 7 checkboxes (RES.001[201] frame 1, ANVIL.EXE 0x3b75b..0x3b8a1)
        D3GRFrame chk;
        if (optGr->numFrames() > 1 && optGr->decodeFrame(1, chk)) {
            if (optFlags_ & 0x08u) video_.blitFrame(chk, 29,  31, 0, 7); // Hands
            if (optFlags_ & 0x10u) video_.blitFrame(chk, 29,  45, 0, 7); // Spells
            if (optFlags_ & 0x20u) video_.blitFrame(chk, 29,  59, 0, 7); // Automap
            if (optFlags_ & 0x02u) video_.blitFrame(chk, 29,  73, 0, 7); // Icon slide
            if (optFlags_ & 0x40u) video_.blitFrame(chk, 155, 171, 0, 7); // Voices
            if (optFlags_ & 0x80u) video_.blitFrame(chk, 155, 185, 0, 7); // Subtitles
            // Automap output radio: Printer (0x04 set) at (29, 136) vs Disk (0x04 clear) at (29, 167)
            video_.blitFrame(chk, 29, (optFlags_ & 0x04u) ? 136 : 167, 0, 7);
        }

        // 3 vertical sliders (RES.001[201] frame 2, ANVIL.EXE 0x3b965..0x3ba34)
        D3GRFrame knob;
        if (optGr->numFrames() > 2 && optGr->decodeFrame(2, knob)) {
            video_.blitFrame(knob, 143, 129 - optVolume_,     0, 7); // Volume (0..80)
            video_.blitFrame(knob, 211,  89 - optBalance_,    0, 7); // Balance (-40..+40)
            video_.blitFrame(knob, 275, 103 - optBrightness_, 0, 7); // Brightness (-40..+40)
        }
    }
}

std::string Game::saveSlotLabel(int slot) {
    char path[64];
    std::snprintf(path, sizeof(path), "saves/save%02d.bin", slot);
    FILE* f = std::fopen(path, "rb");
    if (!f) return "(Empty)";
    uint32_t magic = 0;
    int hIdx = 0, lid = 0;
    bool ok = (std::fread(&magic, 4, 1, f) == 1 && magic == 0x414F4432u &&
               std::fread(&hIdx, sizeof(int), 1, f) == 1 &&
               std::fread(&lid, sizeof(int), 1, f) == 1);
    std::fclose(f);
    if (!ok) return "Saved Game";
    int hi = std::clamp(hIdx, 0, 4);
    std::string hname = res_.getString(static_cast<uint16_t>(733 + hi));
    if (hname.empty()) hname = HERO_NAMES[hi];
    std::string lname = res_.getString(static_cast<uint16_t>(508 + (lid % 32) * 2));
    if (lname.empty()) lname = "Level " + std::to_string(lid);
    return hname + " - " + lname;
}

void Game::renderSaveLoad() {
    // Exact ANVIL.EXE 0x3a9b0..0x3ac2f Save/Load screen:
    // RES.001[198] (0x800100c6) background (f0) + slot bars (f1 @ y=row*17) + RES.001[199]/[200] fonts
    video_.clearRgbOverlay();
    D3GRFrame f;
    const D3GR* slGr = renderer_.getD3GR(makeResId(1, 198));
    if (slGr) {
        if (slGr->palette().present) video_.setPaletteFromD3GR(*slGr);
        else if (const D3GR* uiPal = renderer_.getD3GR(makeResId(1, 25))) {
            if (uiPal->palette().present) video_.setPaletteFromD3GR(*uiPal);
        }
        if (slGr->decodeFrame(0, f)) video_.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
    }

    // Center preview & top-right mini-viewport when opened from in-game (ANVIL.EXE 0x3ab8f..0x3ac03)
    if (!saveLoadFromTitle_) {
        renderMiniViewport(80, 6, 160, 96);
        renderMiniViewport(277, 2, 42, 24);
    }

    const D3GR& fSel  = (fontSaveSel_.numFrames() > 0) ? fontSaveSel_ : fontGold_;
    const D3GR& fNorm = (fontSaveNormal_.numFrames() > 0) ? fontSaveNormal_ : fontWhite_;
    for (int row = 0; row < 5; ++row) {
        int slot = saveScroll_ + row;
        int yOff = row * 17; // 0x11
        if (slGr && slGr->numFrames() > 1 && slGr->decodeFrame(1, f)) {
            video_.blitFrame(f, 0, yOff, 0, 7);
        }
        std::string numStr = std::to_string(slot + 1);
        int nw = video_.measureText(fSel, numStr);
        video_.drawText(fSel, 48 + (32 - nw) / 2, 114 + yOff, numStr, 7);

        const D3GR& rowFont = (slot == saveSelected_) ? fSel : fNorm;
        std::string lbl = saveSlotLabel(slot);
        video_.setClip(80, 111 + yOff, 314, 128 + yOff);
        video_.drawText(rowFont, 80, 114 + yOff, lbl, 7);
        video_.resetClip();
    }
}

void Game::renderLevelUp() {
    // Authentic ANVIL.EXE 0x3db8c..0x3dd50 Level-Up / Skill Allocation screen:
    // RES.001[31] red-axe panel + RES.001[32] Gold Gothic + RES.001[33] White Gothic + RES.001[34] gold orb pips
    D3GRFrame f;
    if (const D3GR* bg = renderer_.getD3GR(makeResId(1, 31))) {
        if (bg->palette().present) video_.setPaletteFromD3GR(*bg);
        if (bg->decodeFrame(0, f)) video_.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
    }
    const D3GR& fg = (fontGold_.numFrames() > 0) ? fontGold_ : fontLarge_;
    const D3GR& fw = (fontWhite_.numFrames() > 0) ? fontWhite_ : fontSmall_;
    const D3GR* orbGr = renderer_.getD3GR(makeResId(1, 34));
    D3GRFrame orbF;
    bool hasOrb = (orbGr && orbGr->decodeFrame(0, orbF));

    std::string title = "Skill Allocation";
    video_.drawText(fg, 160 - video_.measureText(fg, title) / 2, 14, title, 7);
    std::string sub = "Select the skills you wish to improve.";
    video_.drawText(fontSmall_, 160 - video_.measureText(fontSmall_, sub) / 2, 30, sub, 7);
    char poolBuf[32];
    std::snprintf(poolBuf, sizeof(poolBuf), "Pool: %d", player_.skillPoints);
    video_.drawText(fg, 160 - video_.measureText(fg, poolBuf) / 2, 40, poolBuf, 7);

    // Left column: 4 Weapon skills
    for (int i = 0; i < 4; ++i) {
        int y = 58 + i * 22;
        bool sel = (levelUpCursor_ == i);
        video_.drawText(sel ? fg : fw, 24, y, SKILL_NAMES[i], 7);
        for (int p = 0; p < std::min<int>(player_.weaponSkills[i], 10); ++p) {
            if (hasOrb) video_.blitFrame(orbF, 98 + p * 7, y + 2, 0, 7);
        }
    }
    // Right column: 7 Magic schools
    for (int i = 0; i < 7; ++i) {
        int y = 58 + i * 15;
        bool sel = (levelUpCursor_ == 4 + i);
        video_.drawText(fontSmall_, 168, y + 2, SKILL_NAMES[4 + i], sel ? 10 : 7);
        for (int p = 0; p < std::min<int>(player_.magicSchools[i], 10); ++p) {
            if (hasOrb) video_.blitFrame(orbF, 222 + p * 7, y + 1, 0, 7);
        }
    }
    std::string done = "Done";
    bool hovDone = (mouseX_ >= 110 && mouseX_ <= 210 && mouseY_ >= 168);
    video_.drawText(hovDone ? fg : fw, 160 - video_.measureText(fw, done) / 2, 172, done, 7);
}

void Game::renderOutside() {
    video_.clear(0);
    // Exact ANVIL.EXE 0x2ddc4: full-screen 320x200 RES.002 panorama + shared UI palette (0..143) + authentic HUD!
    if (const D3GR* uiPal = renderer_.getD3GR(makeResId(1, 25))) {
        if (uiPal->palette().present) video_.setPaletteFromD3GR(*uiPal);
    }
    if (player_.outsideNode < static_cast<int>(anvilDat_.outside.size())) {
        const auto& node = anvilDat_.outside[player_.outsideNode];
        int16_t fid = anvilDat_.resolveVal(node.headings[player_.outsideHeading].frameId);
        uint32_t resId = makeResId(2, static_cast<uint16_t>(std::max(0, player_.outsideNode - 1)));
        if (const D3GR* bg = renderer_.getD3GR(resId)) {
            if (bg->palette().present) video_.setPaletteFromD3GR(*bg);
            D3GRFrame f;
            uint16_t fi = static_cast<uint16_t>(std::clamp<int>(fid, 0, std::max(0, static_cast<int>(bg->numFrames()) - 1)));
            if (bg->decodeFrame(fi, f)) video_.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
        }
    }
    renderHud();
}

void Game::advanceDialogueQueue() {
    if (!dialogueQueue_.empty()) {
        DialogueLine line = std::move(dialogueQueue_.front());
        dialogueQueue_.pop_front();
        dialogueSpeaking_ = true;
        dialogueCurrentIsPlayer_ = line.isPlayer;
        dialogueLineTimerMs_ = 0;
        dialogueLineMinMs_ = std::max<uint32_t>(1800, static_cast<uint32_t>(line.text.size()) * 55);
        if (line.isPlayer) {
            dialoguePlayerText_ = line.text;
            dialogueNpcText_.clear();
        } else {
            dialogueNpcText_ = line.text;
            dialoguePlayerText_.clear();
        }
        if (line.voiceIdx >= 0 && line.voiceIdx < 0xFFFF && (optFlags_ & 0x40u)) {
            playSpeech(static_cast<uint16_t>(line.voiceIdx));
        }
    } else {
        dialogueSpeaking_ = false;
        dialogueCurrentIsPlayer_ = false;
        dialogueNpcText_.clear();
        dialoguePlayerText_.clear();
        dialogueSlidingTopic_.clear();
        if (dialoguePendingExit_) {
            dialoguePendingExit_ = false;
            mode_ = GameMode::Dungeon;
            renderer_.onLevelLoaded(level_);
        }
    }
}

void Game::drawDialogueSubtitle(const D3GR& font, const std::string& text, int baseY) {
    // Exact ANVIL.EXE 0x35d88..0x35ee5 centered subtitle splitter (width 0..274 = 0x112)
    if (text.empty() || font.numFrames() == 0) return;
    int totalW = video_.measureText(font, text);
    auto drawCentered = [&](const std::string& s, int y) {
        int w = video_.measureText(font, s);
        int x = std::max(0, (274 - w) / 2);
        video_.drawText(font, x, y, s, 7);
    };
    if (totalW >= 0x210) {
        // 3 lines: shift y up by 10 if y > 100 (0x35db1), split at spaces near len/3 and 2*len/3
        if (baseY > 100) baseY -= 10;
        size_t len = text.size();
        size_t p1 = len / 3;
        while (p1 > 0 && text[p1] != ' ') --p1;
        size_t p2 = (2 * len) / 3;
        while (p2 > p1 + 1 && text[p2] != ' ') --p2;
        if (p1 > 0 && p2 > p1 + 1) {
            drawCentered(text.substr(0, p1), baseY - 6);
            drawCentered(text.substr(p1 + 1, p2 - p1 - 1), baseY + 6);
            drawCentered(text.substr(p2 + 1), baseY + 18);
            return;
        }
    }
    if (totalW >= 0x112) {
        // 2 lines: split at space near len/2
        size_t p = text.size() / 2;
        while (p > 0 && text[p] != ' ') --p;
        if (p > 0) {
            drawCentered(text.substr(0, p), baseY - 6);
            drawCentered(text.substr(p + 1), baseY + 6);
            return;
        }
    }
    drawCentered(text, baseY);
}

void Game::renderDialogue() {
    // Exact ANVIL.EXE 0x35ee8..0x35fe5 + 0x35c7c..0x35d86 Dialogue UI over live 3D NPC view:
    // 1. RES.001[79] frame 0 at (0,0) — gold-bordered top-right portrait frame (277, 1, 42, 34)
    D3GRFrame f;
    if (const D3GR* side = renderer_.getD3GR(makeResId(1, 79))) {
        if (side->decodeFrame(0, f)) video_.blitFrame(f, 0, 0, 0, 7);
    }

    // 2. Hero portrait inside top-right gold frame at (278, 2) (ANVIL.EXE 0x35f56..0x35f6d -> 0x15f24):
    //    RES.001[86 + heroIndex], frame 2 when hero is talking (0x36088), frame 0 when idle
    if (const D3GR* port = renderer_.getD3GR(makeResId(1, static_cast<uint16_t>(86 + std::clamp(player_.heroIndex, 0, 4))))) {
        uint16_t pf = (dialogueSpeaking_ && dialogueCurrentIsPlayer_ && port->numFrames() > 2) ? 2 : 0;
        if (port->decodeFrame(pf, f)) {
            video_.blitFrame(f, 278, 2, 0, 7);
        }
    }

    // 3. Exact ANVIL.EXE 0x35f83..0x35f8f: translucent shade-2 sidebar box at x=277 (0x115), y=37 (0x25), w=42 (0x2a), h=162 (0xa2)
    const uint8_t* darkLut = video_.shadeTable(2);
    uint8_t* fb = video_.fb();
    for (int y = 37; y < 199; ++y) {
        for (int x = 277; x < 319; ++x) fb[y * Video::SCREEN_W + x] = darkLut[fb[y * Video::SCREEN_W + x]];
    }

    // 4. Exact ANVIL.EXE 0x35c7c..0x35d86 Topic list in RES.001[2] (fontSmall_) at x=278 (0x116), y=37 + row*10
    if (dialogueSpeaking_ && !dialogueSlidingTopic_.empty()) {
        video_.drawText(fontSmall_, 278, dialogueSlideY_, dialogueSlidingTopic_, 4);
    } else {
        auto topics = encounterVm_.visibleTopics();
        for (size_t i = 0; i < topics.size() && i < 16; ++i) {
            int ty = 37 + static_cast<int>(i) * 10;
            bool hov = (mouseX_ >= 276 && mouseX_ < 320 && mouseY_ >= 36 + static_cast<int>(i) * 10 && mouseY_ < 46 + static_cast<int>(i) * 10);
            int shade = 7;
            if (hov) shade = 10;
            else if (topics[i].flags & 0x04) shade = 4;  // asked/visited (0x35d3b)
            else if (topics[i].flags & 0x02) shade = 10; // highlighted (0x35d48)
            video_.drawText(fontSmall_, 278, ty, topics[i].label, shade);
        }
    }

    // 5. Exact ANVIL.EXE 0x35fa8..0x35fde Subtitles (gated on optFlags_ & 0x80, no dark box!):
    //    NPC speech in Blue Gothic (RES.001[1]) at y = vars[0x67] (20)
    //    Player speech in Gold Gothic (RES.001[0]) at y = 178 (0xb2)
    if (optFlags_ & 0x80u) {
        if (!dialogueNpcText_.empty()) {
            int npcY = (anvilDat_.vars.size() > 0x67 && anvilDat_.vars[0x67] > 0) ? anvilDat_.vars[0x67] : 20;
            const D3GR& nf = (fontBlue_.numFrames() > 0) ? fontBlue_ : fontSmall_;
            drawDialogueSubtitle(nf, dialogueNpcText_, npcY);
        }
        if (!dialoguePlayerText_.empty()) {
            const D3GR& pf = (fontLarge_.numFrames() > 0) ? fontLarge_ : fontSmall_;
            drawDialogueSubtitle(pf, dialoguePlayerText_, 178);
        }
    }
}

bool Game::hasAheadOfType(uint8_t thingType, int maxDist) const {
    for (int d = 1; d <= maxDist; ++d) {
        int tx = (player_.x + DIR_DX[player_.dir & 3] * d) & 63;
        int ty = (player_.y + DIR_DY[player_.dir & 3] * d) & 63;
        uint16_t cur = level_.headAt(tx, ty);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            const auto& t = level_.things[cur];
            if (t.type == thingType) {
                if (thingType == Thing::TYPE_MONSTER && (t.state != 0 || !(t.flags & 0x02))) { cur = t.next; continue; }
                if (thingType == Thing::TYPE_PROP) {
                    // Only interactive props show Open Hand (15): chests (propId 3..7), shrines (0x96), pedestals (0x9E/0x9F), plaques
                    int propId = (resFileNum(t.resId) == 3) ? (static_cast<int>(resIndex(t.resId)) - 0x6D) : -1;
                    bool isChest = (propId >= 3 && propId <= 7);
                    bool isShrineOrPed = (t.resId == makeResId(3, 0x96) || t.resId == makeResId(3, 0x9E) || t.resId == makeResId(3, 0x9F));
                    bool isPlaque = (t.param >= 0x01CC && t.param <= 0x01E4);
                    if (!isChest && !isShrineOrPed && !isPlaque) { cur = t.next; continue; }
                }
                return true;
            }
            cur = t.next;
        }
    }
    return false;
}

int Game::computeDungeonCursor() const {
    // HUD regions always use the gold UI pointer (RES.001[13])
    if (mouseX_ >= 276 && (mouseY_ < 72 || mouseY_ >= 150)) return 13;
    if (mouseX_ < 70) return 10;   // Turn Left arrow
    if (mouseX_ >= 250) return 11; // Turn Right arrow
    if (mouseY_ >= 176) return 9;  // Walk Backward arrow (bottom strip only, so lower chest is clickable!)
    // Center viewport: inspect cell underfoot (items) and directly ahead (or up to 4 cells for ranged weapons)
    int wpnRange = 1;
    if (player_.equippedWeapon >= 0x08 && player_.equippedWeapon <= 0x1B &&
        RpgTables::WEAPON_SKILL[player_.equippedWeapon - 0x08] == 1) {
        wpnRange = 4;
    }
    if (hasAheadOfType(Thing::TYPE_MONSTER, wpnRange)) return 19; // Red fist (attack!)
    if (hasAheadOfType(Thing::TYPE_NPC, 1)) return 18;     // Speech bubble
    // Check underfoot for dropped/looted items
    {
        uint16_t cur = level_.headAt(player_.x, player_.y);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            if (level_.things[cur].type == Thing::TYPE_ITEM) return 15;
            cur = level_.things[cur].next;
        }
    }
    if (hasAheadOfType(Thing::TYPE_DOOR, 1) || hasAheadOfType(Thing::TYPE_ARCH, 1) ||
        hasAheadOfType(Thing::TYPE_SWITCH, 1) || hasAheadOfType(Thing::TYPE_KEYHOLE, 1) ||
        hasAheadOfType(Thing::TYPE_CONTAINER, 1) || hasAheadOfType(Thing::TYPE_PROP, 1) ||
        hasAheadOfType(Thing::TYPE_STAIRS, 1) || hasAheadOfType(Thing::TYPE_ITEM, 1)) {
        return 15; // Open hand (interact/pickup/stairs/chest)
    }
    return 8; // Forward arrow
}

bool Game::outsideCanMoveForward() const {
    if (player_.outsideNode < 0 || static_cast<size_t>(player_.outsideNode) >= anvilDat_.outside.size()) return false;
    const auto& node = anvilDat_.outside[player_.outsideNode];
    int16_t dest = anvilDat_.resolveVal(node.headings[player_.outsideHeading & 15].destNode);
    return (dest != 0 && dest != 0xFE);
}

int Game::computeOutsideCursor() const {
    // Exact ANVIL.EXE RES.001[209] & RES.001[210] Overworld cursors
    if (mouseX_ >= 276 && (mouseY_ < 44 || mouseY_ >= 150)) return 13;
    if (outsideCanMoveForward()) {
        if (mouseX_ < 50) return 10;    // Turn Left
        if (mouseX_ >= 248) return 11;  // Turn Right
        return 8;                       // Go Forward (road / dungeon entry!)
    }
    return (mouseX_ < 160) ? 10 : 11;   // Turn Left / Turn Right
}

void Game::updateDoorAnimations(uint32_t dtMs) {
    doorAnimAccumMs_ += dtMs;
    if (doorAnimAccumMs_ < 90) return;
    doorAnimAccumMs_ = 0;
    for (int i = 0; i < DungeonLevel::MAX_THINGS; ++i) {
        auto& t = level_.things[i];
        if (t.type == Thing::TYPE_ARCH) {
            if (t.state != 0 && t.frame < 5) t.frame++;
            else if (t.state == 0 && t.frame > 0) t.frame--;
        } else if (t.type == Thing::TYPE_PROP) {
            // Exact ANVIL.EXE 0x1a694..0x1a91e prop & torch animations
            uint32_t rid = t.resId;
            if (rid >= makeResId(3, 0x89) && rid <= makeResId(3, 0x8C)) {
                if (t.frame > 0) t.frame = static_cast<uint8_t>(1 + (std::rand() % 4));
            } else if (rid == makeResId(3, 0x7A) || rid == makeResId(3, 0x99) || rid == makeResId(3, 0xC0)) {
                t.frame = static_cast<uint8_t>((t.frame + 1) % 10);
            } else if (rid == makeResId(3, 0xBE)) {
                // Static held prop
            } else if (rid == makeResId(3, 0x9E)) {
                // Exact ANVIL.EXE 0x1a70e..0x1a7fc: Mana Fountain state machine (0=idle 0..11, 1=partial, 2=full SP restore)
                if (t.state == 0) {
                    t.frame = (t.frame > 11) ? 0 : static_cast<uint8_t>((t.frame + 1) % 12);
                } else if (t.state == 2) {
                    if (t.frame < 11) t.frame++;
                    else {
                        t.frame++;
                        if (t.frame == 20) {
                            player_.sp = player_.maxSp;
                            logMessage("Your mana is fully restored!");
                        }
                        if (t.frame >= 27) t.state = 0;
                    }
                } else if (t.state == 1) {
                    if (t.frame < 11) t.frame++;
                    else if (t.frame == 11) t.frame = 28;
                    else {
                        t.frame++;
                        if (t.frame == 36) {
                            player_.sp = std::min(player_.maxSp, player_.sp + 8 + (std::rand() % 9));
                            logMessage("You regain some mana.");
                        }
                        if (t.frame >= 43) t.state = 0;
                    }
                }
            } else if (rid == makeResId(3, 0x9F)) {
                // Exact ANVIL.EXE 0x1a7fd..0x1a8b5: Healing Fountain state machine (0=idle, 1=partial, 2=full HP + cure poison)
                if (t.state == 0) {
                    if (t.frame > 0) t.frame = static_cast<uint8_t>(1 + (std::rand() % 4));
                } else if (t.state == 2) {
                    t.frame++;
                    if (t.frame >= 18) {
                        player_.hp = player_.maxHp;
                        player_.poisoned = false;
                        exertionPoints_ = 0; // Exact ANVIL.EXE 0x1a859: Healing Fountain clears exertion!
                        t.state = 0;
                        logMessage("Your health is fully restored!");
                    }
                } else if (t.state == 1) {
                    t.frame = (t.frame == 0) ? 19 : static_cast<uint8_t>(t.frame + 1);
                    if (t.frame >= 37) {
                        player_.hp = std::min(player_.maxHp, player_.hp + 10 + (std::rand() % 11));
                        t.state = 0;
                        logMessage("You feel revitalized.");
                    }
                }
            } else if (rid >= makeResId(3, 0x70) && rid <= makeResId(3, 0x74)) {
                // Exact ANVIL.EXE 0x17c09..0x17c22 & 0x1a8b7: chests animate open ONLY when opened (state != 0)
                if (t.state != 0) {
                    if (const D3GR* gr = renderer_.getD3GR(rid)) {
                        if (t.frame + 1 < gr->numFrames()) t.frame++;
                    }
                }
            } else if (t.frame > 0) {
                // Exact ANVIL.EXE 0x1a8b7..0x1a91e: ALL other props only advance one-shot once triggered (frame > 0)!
                if (const D3GR* gr = renderer_.getD3GR(rid)) {
                    if (t.frame + 1 < gr->numFrames()) {
                        t.frame++;
                    } else if (rid == makeResId(3, 0xB0)) {
                        level_.unlinkThing(i);
                        t.type = Thing::TYPE_FREE;
                    }
                }
            }
        }
    }
}

void Game::renderCursor() {
    // Authentic cursor-held item icon in Inventory mode (ANVIL.EXE RES.001[204])
    if (mode_ == GameMode::Inventory && heldItem_ >= 0) {
        if (const D3GR* igr = renderer_.getD3GR(makeResId(6, static_cast<uint16_t>(0x011D + heldItem_)))) {
            D3GRFrame icon;
            if (igr->decodeFrame(0, icon) && !icon.pixels.empty()) {
                int32_t div = (icon.width > 24 || icon.height > 24)
                                  ? static_cast<int32_t>((static_cast<int64_t>(std::max(icon.width, icon.height)) << 16) / 24)
                                  : 0x10000;
                int sw = static_cast<int>((static_cast<int64_t>(icon.width) << 16) / div);
                int sh = static_cast<int>((static_cast<int64_t>(icon.height) << 16) / div);
                int ox = static_cast<int>((static_cast<int64_t>(icon.xOffset) << 16) / div);
                int oy = static_cast<int>((static_cast<int64_t>(icon.yOffset) << 16) / div);
                video_.blitFrameScaled(icon, mouseX_ - sw / 2 - ox, mouseY_ - sh / 2 - oy, div, div, 0, 7);
                return;
            }
        }
    }

    int curId = 13; // Gold UI pointer (RES.001[13]) by default on menus/inventory/automap
    if (mode_ == GameMode::Intro) curId = 16;
    else if (mode_ == GameMode::Dungeon) curId = computeDungeonCursor();
    else if (mode_ == GameMode::Outside) curId = computeOutsideCursor();

    if (const D3GR* cgr = renderer_.getD3GR(makeResId(1, static_cast<uint16_t>(curId)))) {
        D3GRFrame cf;
        if (cgr->decodeFrame(0, cf) && !cf.pixels.empty()) {
            D3GRHotspot hs = cgr->hotspot(0);
            video_.blitFrame(cf, mouseX_ - hs.x, mouseY_ - hs.y, 0, 7);
            return;
        }
    }
    if (!cursorFrame_.pixels.empty()) {
        video_.blitFrame(cursorFrame_, mouseX_ - cursorHotspot_.x, mouseY_ - cursorHotspot_.y, 0, 7);
    }
}

void Game::renderScrollReader() {
    // Exact ANVIL.EXE 0x325b8..0x32ad0 Scroll & Plaque Reader UI:
    // Scroll: RES.001[83] + optional RES.001[223] illustration (frames 0..13), RES.001[5] font, x=26..294, y=26 (or 76), step 10
    // Plaque: RES.001[228], RES.001[227] font, x=54..214, y=30..190, step 10
    uint16_t bgRes = scrollReaderIsPlaque_ ? 228 : 83;
    D3GRFrame f;
    if (const D3GR* bg = renderer_.getD3GR(makeResId(1, bgRes))) {
        if (bg->palette().present) video_.setPaletteFromD3GR(*bg);
        if (bg->decodeFrame(0, f)) video_.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
    }
    if (!scrollReaderIsPlaque_ && scrollReaderIllustFrame_ >= 0) {
        if (const D3GR* ill = renderer_.getD3GR(makeResId(1, 223))) {
            uint16_t fr = static_cast<uint16_t>(scrollReaderIllustFrame_);
            if (fr < ill->numFrames() && ill->decodeFrame(fr, f)) {
                video_.blitFrame(f, 0, 0, 0, 7);
            }
        }
    }
    const D3GR& font = scrollReaderIsPlaque_
        ? ((fontPlaque_.numFrames() > 0) ? fontPlaque_ : fontSmall_)
        : ((fontScroll_.numFrames() > 0) ? fontScroll_ : fontJournal_);
    int startX = scrollReaderIsPlaque_ ? 54 : 26;
    int maxX   = scrollReaderIsPlaque_ ? 214 : 294;
    int startY = scrollReaderIsPlaque_ ? 30 : (scrollReaderIllustFrame_ >= 0 ? 76 : 26);
    int maxY   = scrollReaderIsPlaque_ ? 190 : 186;

    int cx = startX, cy = startY;
    int spaceW = std::max(3, video_.measureText(font, " "));
    size_t pos = 0;
    while (pos < scrollReaderText_.size() && cy < maxY) {
        while (pos < scrollReaderText_.size() && scrollReaderText_[pos] == ' ') ++pos;
        if (pos >= scrollReaderText_.size()) break;
        size_t end = scrollReaderText_.find(' ', pos);
        if (end == std::string::npos) end = scrollReaderText_.size();
        std::string word = scrollReaderText_.substr(pos, end - pos);
        int ww = video_.measureText(font, word);
        if (cx > startX && cx + ww > maxX) {
            cx = startX;
            cy += 10;
            if (cy >= maxY) break;
        }
        video_.drawText(font, cx, cy, word, 7);
        cx += ww + spaceW;
        pos = end + 1;
    }
}

void Game::render() {
    switch (mode_) {
        case GameMode::Intro:
            dfa_.render(video_, fontSubtitle_.numFrames() > 0 ? &fontSubtitle_ : &fontSmall_);
            break;
        case GameMode::TitleMenu:
            renderTitleMenu();
            break;
        case GameMode::HeroSelect:
            renderHeroSelect();
            break;
        case GameMode::Dungeon:
            if (turning_) {
                renderer_.renderTurnView(level_, player_.x, player_.y, turnPrimaryDir_, turnAltDir_, turnPhases_[turnStepIdx_]);
            } else {
                renderer_.renderView(level_, player_.x, player_.y, player_.dir, stepPhase_);
            }
            renderHud();
            renderCursor();
            break;
        case GameMode::Automap:
            if (const D3GR* parch = renderer_.getD3GR(makeResId(1, 83))) {
                if (parch->palette().present) video_.setPaletteFromD3GR(*parch);
                D3GRFrame f;
                if (parch->decodeFrame(0, f)) video_.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
            }
            renderer_.renderAutomap(level_, player_.x, player_.y, player_.dir, automapPanX_, automapPanY_);
            renderMiniViewport(276, 2, 42, 24);
            // Automap cell text note display / inline editor (press N to annotate current cell)
            {
                uint32_t ck = (static_cast<uint32_t>(player_.levelId & 0x3F) << 12) |
                              (static_cast<uint32_t>(player_.y & 63) << 6) |
                              static_cast<uint32_t>(player_.x & 63);
                if (automapEditingNote_) {
                    video_.fillRect(8, 184, 234, 12, 1);
                    video_.drawText(fontSmall_, 12, 187, "Note: " + automapNoteDraft_ + "_", 7);
                } else {
                    auto nit = player_.mapNotes.find(ck);
                    if (nit != player_.mapNotes.end() && !nit->second.empty()) {
                        video_.fillRect(8, 184, 234, 12, 1);
                        video_.drawText(fontSmall_, 12, 187, "Note: " + nit->second, 7);
                    }
                }
            }
            renderCursor();
            break;
        case GameMode::Inventory:
            renderInventory();
            renderCursor();
            break;
        case GameMode::Journal:
            renderJournal();
            renderCursor();
            break;
        case GameMode::Spellbook:
            renderSpellbook();
            renderCursor();
            break;
        case GameMode::Options:
            renderOptions();
            renderCursor();
            break;
        case GameMode::SaveLoad:
            renderSaveLoad();
            renderCursor();
            break;
        case GameMode::LevelUp:
            renderer_.renderView(level_, player_.x, player_.y, player_.dir, 0);
            renderLevelUp();
            renderCursor();
            break;
        case GameMode::Dialogue:
            renderer_.renderView(level_, player_.x, player_.y, player_.dir, 0);
            renderDialogue();
            renderCursor();
            break;
        case GameMode::ScrollReader:
            renderScrollReader();
            renderCursor();
            break;
        case GameMode::Outside:
            renderOutside();
            renderCursor();
            break;
        case GameMode::GameOver: {
            video_.clear(0);
            D3GRFrame f;
            if (const D3GR* bg = renderer_.getD3GR(makeResId(1, 31))) {
                if (bg->decodeFrame(0, f)) video_.blitFrame(f, 0, 0, 0, 7);
            }
            const D3GR& fg = (fontGold_.numFrames() > 0) ? fontGold_ : fontLarge_;
            const D3GR& fw = (fontWhite_.numFrames() > 0) ? fontWhite_ : fontSmall_;
            std::string t = loc_.tr("gameover.title");
            std::string s1 = "Load Last Save";
            std::string s2 = "Return to Title";
            video_.drawText(fg, 160 - video_.measureText(fg, t) / 2, 54, t, 7);
            video_.drawText(fw, 160 - video_.measureText(fw, s1) / 2, 100, s1, 7);
            video_.drawText(fw, 160 - video_.measureText(fw, s2) / 2, 124, s2, 7);
            renderCursor();
            break;
        }
    }
    video_.present();
}

void Game::run() {
    uint32_t lastTick = sysGetTicksMs();
    while (running_) {
        uint32_t now = sysGetTicksMs();
        uint32_t dt = now - lastTick;
        lastTick = now;
        if (dt > 100) dt = 100;

        handleEvents();
        update(dt);
        render();

        sysDelayMs(16);
    }
}
