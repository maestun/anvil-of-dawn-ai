#include "game.h"
#include "constants.h"
#include "rpg_tables.h"
#include "sys/sys.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

template <typename T>
bool writePod(SysFile* f, const T& val) {
    return sysFileWrite(f, &val, sizeof(T)) == sizeof(T);
}

template <typename T>
bool readPod(SysFile* f, T& val) {
    return sysFileRead(f, &val, sizeof(T)) == sizeof(T);
}

template <typename T>
void readCappedVec(SysFile* f, std::vector<T>& out, uint32_t maxCap) {
    uint32_t count = 0;
    if (!readPod(f, count)) {
        out.clear();
        return;
    }
    uint32_t toRead = std::min<uint32_t>(count, maxCap);
    out.resize(toRead);
    if (toRead > 0) sysFileRead(f, out.data(), toRead * sizeof(T));
    if (count > toRead) {
        sysFileSeek(f, static_cast<int64_t>((count - toRead) * sizeof(T)), SysSeekOrigin::Cur);
    }
}

} // namespace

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
    _scriptHost.playerX = &_player.x;
    _scriptHost.playerY = &_player.y;
    _scriptHost.playerDir = &_player.dir;
    _scriptHost.playerHp = &_player.hp;
    _scriptHost.playerMaxHp = &_player.maxHp;
    _scriptHost.playerSp = &_player.sp;
    _scriptHost.heroIdx = &_player.heroIndex;

    _scriptHost.log = [this](const std::string& s) { logMessage(s); };
    _scriptHost.playSfx = [this](uint16_t idx) { playSfx(idx); };
    _scriptHost.playSpeech = [this](uint16_t idx) { playSpeech(idx); };
    _scriptHost.playDfa = [this](const std::string& fn) {
        playCutscene({fn}, _mode == GameMode::Dialogue ? GameMode::Dialogue : GameMode::Dungeon);
    };
    _scriptHost.addJournal = [this](int id) { addJournalEntry(id); };
    _scriptHost.learnSpell = [this](int spellId) {
        for (int b = 0; b < 24; ++b) {
            if (RpgTables::BOOK_TO_SPELL[b] == spellId) {
                _player.knownSpells[b] = true;
                // Auto-select first learned spell so it immediately appears in the HUD Spell Orb!
                if (_player.selectedSpellBookIdx < 0 || !_player.knownSpells[_player.selectedSpellBookIdx]) {
                    _player.selectedSpellBookIdx = b;
                }
                logMessage("Learned spell: " + spellName(b));
                break;
            }
        }
    };
    _scriptHost.castTrapSpell = [this](int spellId, int x, int y, int dir) {
        castSpellById(spellId, x, y, dir, true);
    };
    _scriptHost.hasOrTakeItem = [this](uint16_t itemId, bool remove) -> bool {
        if (_player.equippedWeapon == static_cast<int16_t>(itemId)) {
            if (remove) _player.equippedWeapon = -1;
            return true;
        }
        if (_player.equippedArmor == static_cast<int16_t>(itemId)) {
            if (remove) _player.equippedArmor = -1;
            return true;
        }
        if (_player.equippedAmulet == static_cast<int16_t>(itemId)) {
            if (remove) _player.equippedAmulet = -1;
            return true;
        }
        if (_heldItem == static_cast<int16_t>(itemId)) {
            if (remove) _heldItem = -1;
            return true;
        }
        auto it = std::find(_player.inventory.begin(), _player.inventory.end(), itemId);
        if (it != _player.inventory.end()) {
            if (remove) _player.inventory.erase(it);
            return true;
        }
        for (auto& kv : _player.containerContents) {
            auto cit = std::find(kv.second.begin(), kv.second.end(), itemId);
            if (cit != kv.second.end()) {
                if (remove) kv.second.erase(cit);
                return true;
            }
        }
        return false;
    };
    _scriptHost.giveItem = [this](uint16_t itemId) {
        _player.inventory.push_back(itemId);
        logMessage(_loc.fmt("log.pickup", {itemName(itemId)}));
    };
    _scriptHost.healFull = [this]() {
        _player.hp = _player.maxHp;
        _player.poisoned = false;
    };
    _scriptHost.damagePlayer = [this](int dmg) {
        if (dmg <= 0) return;
        // Fire Haven / Reflections of the Lake halve magical & trap damage
        if (_player.fireHavenMs > 0 || _player.reflectionsMs > 0) {
            dmg = std::max(1, dmg / 2);
        }
        _player.hp = std::max(0, _player.hp - dmg);
        _hurtFlashMs = 160;
        if (_player.hp == 0) {
            if (_player.soulLinkMs > 0) {
                _player.soulLinkMs = 0;
                _player.hp = std::max(1, _player.maxHp / 3);
                logMessage("Soul Link saves you from death!");
                return;
            }
            const char* failDfa = hasItemAnywhere(0xBB) ? "failendb.dfa" : "failenda.dfa";
            if (_vfs.exists(failDfa)) playCutscene({failDfa}, GameMode::GameOver);
            else _mode = GameMode::GameOver;
        }
    };
    _scriptHost.teleportPlayer = [this](int lvl, int x, int y, int dir) {
        logMessage(_loc.tr("log.teleport"));
        if (lvl != _player.levelId && lvl >= 0 && lvl < 32) {
            // Exact ANVIL.EXE 0x204eb: play pit transition DFA p%02d%02d.dfa if present
            char pitDfa[32];
            std::snprintf(pitDfa, sizeof(pitDfa), "p%02d%02d.dfa", _player.levelId, lvl);
            if (_vfs.exists(pitDfa)) {
                _pendingDungeonLvl = lvl;
                _pendingDungeonX = x & aod::MAP_MASK;
                _pendingDungeonY = y & aod::MAP_MASK;
                _pendingDungeonDir = dir & 3;
                playCutscene({pitDfa}, GameMode::Dungeon);
                return;
            }
            playSfx(aod::SFX_DOOR_SLIDE); // ANVIL.EXE 0x19bc8: 284 + 0x17 teleport SFX
            enterLevel(lvl, x, y, dir);
        } else {
            playSfx(aod::SFX_DOOR_SLIDE);
            _player.x = x & aod::MAP_MASK; _player.y = y & aod::MAP_MASK; _player.dir = dir & 3;
        }
    };
    _scriptHost.showDialogueLine = [this](const std::string& text, bool isPlayer, int voiceIdx) {
        _dialogueQueue.push_back({text, isPlayer, voiceIdx});
        if (!_dialogueSpeaking) advanceDialogueQueue();
    };
    _scriptHost.waitDialogueMs = [this](uint32_t ms) {
        if (_dialogueSpeaking) _dialogueLineMinMs += ms;
    };
    _scriptHost.setNpcFrame = [this](uint8_t stateIdx) {
        // Exact ANVIL.EXE 0x20ecc..0x20f38: EncounterVM opcode 0x11 sets NPC AnimScript state (0..9)
        int fx = (_player.x + DIR_DX[_player.dir]) & aod::MAP_MASK;
        int fy = (_player.y + DIR_DY[_player.dir]) & aod::MAP_MASK;
        uint16_t cur = _level.headAt(fx, fy);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            auto& t = _level.things[cur];
            if (t.type == Thing::TYPE_NPC && t.param < _level.monsters.size()) {
                auto& m = _level.monsters[t.param];
                const auto& as = getOrLoadAnimScript(static_cast<uint16_t>(aod::NPC_SCRIPT_BASE + m.monsterType));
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
    _scriptHost.despawnCurrentNpc = [this](int /*encId*/) {
        int fx = (_player.x + DIR_DX[_player.dir]) & aod::MAP_MASK;
        int fy = (_player.y + DIR_DY[_player.dir]) & aod::MAP_MASK;
        uint16_t cur = _level.headAt(fx, fy);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            uint16_t nxt = _level.things[cur].next;
            if (_level.things[cur].type == Thing::TYPE_NPC) {
                _level.unlinkThing(cur);
                _level.things[cur].type = Thing::TYPE_FREE;
                break;
            }
            cur = nxt;
        }
    };
    _scriptHost.killPlayer = [this]() {
        _player.hp = 0;
        _mode = GameMode::GameOver;
    };
    _scriptHost.onEndEncounter = [this]() {
        if (_dialogueSpeaking || !_dialogueQueue.empty()) {
            // Let queued farewell/exit speech lines finish playing before closing dialogue!
            _dialoguePendingExit = true;
            return;
        }
        _dialoguePendingExit = false;
        _dialogueNpcText.clear();
        _dialoguePlayerText.clear();
        _dialogueSlidingTopic.clear();
        _mode = GameMode::Dungeon;
        _renderer.onLevelLoaded(_level);
    };

    _triggerVm.init(&_level, &_res, &_anvilDat, &_scriptHost);
    _encounterVm.init(&_anvilDat, &_res, &_triggerVm, &_scriptHost);
}

bool Game::init(const std::string& dataDir, bool skipIntro, int startLevel, const std::string& lang) {
    _loc.init(dataDir, lang);

    if (!_vfs.init(dataDir)) {
        std::fprintf(stderr, "Error: Could not open game data directory '%s'\n", dataDir.c_str());
        return false;
    }
    if (!_res.init(&_vfs)) {
        std::fprintf(stderr, "Error: Could not initialize RES.000..RES.009 archives\n");
        return false;
    }
    if (!_anvilDat.load(_vfs)) {
        std::fprintf(stderr, "Warning: Could not load ANVIL.DAT (overworld/encounters unavailable)\n");
    }

    if (const auto* f = _res.get(1, 2))   _fontSmall.parse(*f);
    if (const auto* f = _res.get(1, 0))   _fontLarge.parse(*f);
    if (const auto* f = _res.get(1, 1))   _fontBlue.parse(*f);
    if (const auto* f = _res.get(1, 3))   _fontJournal.parse(*f); // Exact ANVIL.EXE 0x3192a: RES.001[3]
    if (const auto* f = _res.get(1, 224)) _fontSpellbook.parse(*f);
    if (const auto* f = _res.get(1, 6))   _fontOrange.parse(*f);
    if (const auto* f = _res.get(1, 32))  _fontGold.parse(*f);
    if (const auto* f = _res.get(1, 33))  _fontWhite.parse(*f);
    if (const auto* f = _res.get(1, 199)) _fontSaveNormal.parse(*f);
    if (const auto* f = _res.get(1, 200)) _fontSaveSel.parse(*f);
    if (const auto* f = _res.get(1, 5))   _fontScroll.parse(*f);
    if (const auto* f = _res.get(1, 227)) _fontPlaque.parse(*f);
    if (const auto* f = _res.get(1, 226)) _fontSubtitle.parse(*f);
    if (const auto* c = _res.get(1, 8)) {
        if (_cursorGr.parse(*c)) {
            _cursorGr.decodeFrame(0, _cursorFrame);
            _cursorHotspot = _cursorGr.hotspot(0);
        }
    }

    if (!_video.init("Anvil of Dawn", 3)) {
        std::fprintf(stderr, "Error: Failed to initialize video backend: %s\n", sysGetLastError());
        return false;
    }
    _audio.init();
    _renderer.init(&_res, &_video);
    setupScriptHost();

    applyUiPalette();
    loadOptions();
    sysSetCursorVisible(false);

    _running = true;

    if (startLevel >= 0) {
        startNewGame(0);
        enterLevel(startLevel);
    } else if (!skipIntro) {
        startIntroSequence();
    } else {
        _mode = GameMode::TitleMenu;
        playMusic(aod::MUSIC_TITLE_THEME);
    }
    return true;
}

bool Game::runSelfTest(const std::string& dumpDir) {
    std::printf("[SelfTest] VFS dataDir: %s\n", _vfs.dataDir().c_str());
    for (int i = 0; i < 10; ++i) {
        std::printf("  RES.%03d: %u entries\n", i, _res.entryCount(i));
    }
    std::printf("  ANVIL.DAT: %zu vars, %zu outside nodes, %zu encounters\n",
                _anvilDat.vars.size(), _anvilDat.outside.size(), _anvilDat.encounters.size());

    int okLevels = 0;
    for (int lid = 0; lid < 32; ++lid) {
        DungeonLevel tmp;
        if (tmp.load(_vfs, lid)) ++okLevels;
    }
    DungeonLevel aod99;
    bool ok99 = aod99.load(_vfs, 99);
    std::printf("  LEVELS.DAT: %d/32 levels loaded, AOD99.LVL=%s\n", okLevels, ok99 ? "OK" : "FAIL");

    bool okL0 = _level.load(_vfs, 0);
    int okFrames = 0;
    if (okL0) {
        if (const D3GR* w = _renderer.getD3GR(_level.tilesetBaseRes())) {
            D3GRFrame fr;
            for (uint16_t i = 0; i < w->numFrames(); ++i) {
                if (w->decodeFrame(i, fr)) ++okFrames;
            }
            std::printf("  D3GR tileset %d wall frames decoded: %d/%u\n", _level.tilesetId, okFrames, w->numFrames());
        }
    }

    DfaPlayer testDfa;
    bool okDfa = false;
    int dfaFrames = 0;
    if (testDfa.open(_vfs, &_res, nullptr, "01CZZ.DFA")) {
        okDfa = true;
        while (!testDfa.isFinished() && dfaFrames < 5) {
            if (!testDfa.stepFrame(_video)) break;
            ++dfaFrames;
        }
        testDfa.close();
    }
    std::printf("  DFA 01CZZ.DFA: %s (%d test frames decoded)\n", okDfa ? "OK" : "FAIL", dfaFrames);

    // Test Level Trigger VM on level 0
    _triggerVm.execTrigger(0);

    // Test Encounter Dialogue VM on encounter 0 (greeting + visible topics + end)
    bool okEnc = _encounterVm.startEncounter(0);
    auto topics = _encounterVm.visibleTopics();
    std::printf("  EncounterVM[0]: %s (%zu visible topics)\n",
                okEnc ? "OK" : "FAIL", topics.size());
    if (okEnc) {
        _dialogueQueue.clear();
        _dialogueSpeaking = false;
        _dialoguePendingExit = false;
        _encounterVm.endEncounter();
    }

    // Test AnimScript parser on monster 0 (RES.000[2])
    AnimScript testAnim;
    bool okAnim = testAnim.load(_res, 2);
    std::printf("  AnimScript RES.000[2]: %s (%zu states)\n", okAnim ? "OK" : "FAIL", testAnim.states.size());

    // Test Smooth 90-degree Turn Renderer
    bool okTurn = false;
    if (okL0) {
        int sx, sy, sd;
        _level.findStartCell(sx, sy, sd);
        _renderer.onLevelLoaded(_level);
        _renderer.renderTurnView(_level, sx, sy, sd, (sd + 3) & 3, 1);
        int nzTurn = 0;
        for (int i = 0; i < Video::SCREEN_W * Video::SCREEN_H; ++i) if (_video.fb()[i] != 0) ++nzTurn;
        okTurn = (nzTurn > 10000);
        std::printf("  Smooth Turn render test: %d non-zero pixels (%s)\n", nzTurn, okTurn ? "OK" : "FAIL");

        _renderer.renderView(_level, sx, sy, sd, 0);
        int nonZero = 0;
        for (int i = 0; i < Video::SCREEN_W * Video::SCREEN_H; ++i) if (_video.fb()[i] != 0) ++nonZero;
        std::printf("  Dungeon render test (L0 @ %d,%d dir=%d): %d non-zero pixels\n", sx, sy, sd, nonZero);
        if (!dumpDir.empty()) {
            // Match exact DOSBox Grand Palace Halls start: Level 0 @ (14,10) facing North (0)
            _player.heroIndex = 2; // Brice (center warrior, matching DOSBox capture)
            _player.name = _res.getString(735);
            if (_player.name.empty()) _player.name = HERO_NAMES[2];
            readHeroPresetStats(2, _player.strength, _player.stamina, _player.agility, _player.power);
            _player.maxHp = _player.hp = (_player.strength + _player.stamina) * 10; // ANVIL.EXE 0x29119
            _player.maxSp = _player.sp = _player.power * 100;                       // ANVIL.EXE 0x2915d
            _player.x = 14; _player.y = 10; _player.dir = 0;
            _player.inventory = {0x08, 0x7B, 0x7C, 0x44, 0x1D};
            _renderer.renderView(_level, 14, 10, 0, 0);
            renderHud();
            _video.savePpm(dumpDir + "/dungeon_p0.ppm");

            // Chest at (14,11) viewed from (14,10) facing South (dir=2, matching DOSBox 10_turn_south.png)
            _player.dir = 2;
            _renderer.renderView(_level, 14, 9, 2, 0);
            _video.savePpm(dumpDir + "/chest_fwd2.ppm");
            _renderer.renderView(_level, 14, 10, 2, 0);
            renderHud();
            _video.savePpm(dumpDir + "/chest_fwd1.ppm");

            // Level 0 Door/Stairs at (17,10) viewed from (16,10) facing East (dir=1)
            _renderer.renderView(_level, 16, 10, 1, 0);
            _video.savePpm(dumpDir + "/door_l0.ppm");

            // Level 0 Soldier NPC at (14,6) viewed from (14,7) facing North (dir=0)
            initLevelNpcs();
            _renderer.renderView(_level, 14, 7, 0, 0);
            renderHud();
            _video.savePpm(dumpDir + "/soldier_l0.ppm");

            // If user save00/save01 exist, verify chest stability & NPC 5 rendering
            if (loadGame(0)) {
                int aliveMon = 0, deadMon = 0;
                for (const auto& m : _level.monsters) {
                    if (!m.isNpc) { if (m.active) ++aliveMon; else ++deadMon; }
                }
                std::printf("  Save00 L%d monsters: %d alive, %d dead (restored from 1LVL)\n",
                            _level.levelId, aliveMon, deadMon);
                _renderer.renderView(_level, _player.x, _player.y, _player.dir, 0);
                renderHud();
                _video.savePpm(dumpDir + "/save0_t0.ppm");
                for (int k = 0; k < 15; ++k) updateDoorAnimations(100);
                _renderer.renderView(_level, _player.x, _player.y, _player.dir, 0);
                renderHud();
                _video.savePpm(dumpDir + "/save0_t1500.ppm");
            }
            if (loadGame(1)) {
                _renderer.renderView(_level, _player.x, _player.y, _player.dir, 0);
                renderHud();
                _video.savePpm(dumpDir + "/save1_npc.ppm");
            }
            enterLevel(0, 14, 7, 0);

            // Smooth walk phases 1, 2, 3 from (14,10) facing North
            for (int sp = 1; sp <= 3; ++sp) {
                _renderer.renderView(_level, 14, 10, 0, sp);
                _video.savePpm(dumpDir + "/step_p" + std::to_string(sp) + ".ppm");
            }

            // Level 1 dungeon view (monsters + torches + dungeon tileset)
            DungeonLevel lvl1;
            if (lvl1.load(_vfs, 1)) {
                int l1x, l1y, l1d;
                lvl1.findStartCell(l1x, l1y, l1d);
                _renderer.onLevelLoaded(lvl1);
                _renderer.renderView(lvl1, l1x, l1y, l1d, 0);
                renderHud();
                _video.savePpm(dumpDir + "/level1_start.ppm");
                _renderer.onLevelLoaded(_level);
            }

            // Smooth 90-degree turn frames (with dungeon palette still active!)
            for (int tp = 0; tp < 3; ++tp) {
                _renderer.renderTurnView(_level, sx, sy, sd, (sd + 3) & 3, tp);
                _video.savePpm(dumpDir + "/turn_p" + std::to_string(tp) + ".ppm");
            }

            // Hero select hovering Hero 2 (Brice, matching DOSBox 06_after_hero.png!)
            _mode = GameMode::HeroSelect;
            _heroHover = 2;
            _heroSelected = 2;
            _heroDetailOpen = false;
            _heroCustomizeMode = false;
            _heroAnimActive = false;
            renderHeroSelect();
            _video.savePpm(dumpDir + "/heroes_h0.ppm");

            // Hero More Detail overlay (exact ANVIL.EXE 0x29757..0x29833)
            _heroDetailOpen = true;
            renderHeroSelect();
            _video.savePpm(dumpDir + "/heroes_detail.ppm");
            _heroDetailOpen = false;
            _mode = GameMode::Dungeon;

            // Save/Load screen opened from Title Menu (verify RES.001[25] palette overrides RES.001[202]!)
            renderTitleMenu();
            _saveLoadFromTitle = true;
            renderSaveLoad();
            _video.savePpm(dumpDir + "/saveload.ppm");
            _saveLoadFromTitle = false;

            // Automap
            if (const D3GR* parch = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_PARCHMENT_BG))) {
                if (parch->palette().present) _video.setPaletteFromD3GR(*parch);
                D3GRFrame f;
                if (parch->decodeFrame(0, f)) _video.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
            }
            _renderer.renderAutomap(_level, sx, sy, sd);
            renderMiniViewport(276, 2, 42, 24);
            _video.savePpm(dumpDir + "/automap.ppm");

            // Inventory
            renderInventory();
            _video.savePpm(dumpDir + "/inventory.ppm");

            // Spellbook (exact ANVIL.EXE 0x31e6c..0x320ee: RES.001[84] + RES.001[222] + RES.001[224])
            _player.knownSpells[0] = true;
            _player.selectedSpellBookIdx = 0;
            renderSpellbook();
            _video.savePpm(dumpDir + "/spellbook.ppm");
            _player.selectedSpellBookIdx = -1;

            // Journal (exact ANVIL.EXE 0x31920..0x31aff: RES.001[82] + RES.001[3], no HUD)
            _player.journal = {1};
            _journalPage = 0;
            renderJournal();
            _video.savePpm(dumpDir + "/journal.ppm");
            _player.journal.clear();

            // Illustrated Spell Scroll Reader test (ANVIL.EXE 0x325b8: RES.001[83] + RES.001[223][1] + RES.001[5])
            openScrollReader(0x45, GameMode::Dungeon);
            renderScrollReader();
            _video.savePpm(dumpDir + "/scroll_reader.ppm");
            _mode = GameMode::Dungeon;

            // Stairs transition DFA test (S0001.DFA frame 12)
            {
                DfaPlayer stairDfa;
                if (stairDfa.open(_vfs, &_res, nullptr, "s0001.dfa")) {
                    for (int i = 0; i < 12 && !stairDfa.isFinished(); ++i) stairDfa.stepFrame(_video);
                    stairDfa.render(_video, nullptr);
                    _video.savePpm(dumpDir + "/stairs_dfa.ppm");
                    stairDfa.close();
                }
            }

            // Options modal (RES.001[31]) & Dialogue overlay (ANVIL.EXE 0x35ee8..0x35fe5: RES.001[79] + portrait + topics + subtitles)
            _renderer.onLevelLoaded(_level);
            _renderer.renderView(_level, 14, 7, 0, 0);
            _encounterVm.startEncounter(2); // Armorer Tal: unlocks Greet + News topics
            _dialogueQueue.clear();
            _dialogueSpeaking = false;
            _dialogueSlidingTopic.clear();
            _dialogueNpcText = "With apologies from my Lady, you may not. No one may take this passage today.";
            _dialoguePlayerText.clear();
            renderDialogue();
            _video.savePpm(dumpDir + "/dialogue.ppm");
            _dialogueNpcText.clear();
            _dialoguePlayerText.clear();
            _dialoguePendingExit = false;
            _encounterVm.endEncounter();

            _renderer.renderView(_level, 14, 10, 0, 0);
            renderOptions();
            _video.savePpm(dumpDir + "/options.ppm");

            // Save/Load screen (RES.001[198] + RES.001[199]/[200]) & Level-Up screen (RES.001[31])
            _saveLoadFromTitle = false;
            renderSaveLoad();
            _video.savePpm(dumpDir + "/saveload.ppm");

            _renderer.renderView(_level, 14, 10, 0, 0);
            _player.skillPoints = 4;
            renderLevelUp();
            _video.savePpm(dumpDir + "/levelup.ppm");
            _player.skillPoints = 0;

            // Multi-tileset verification across Levels 2, 5, 10
            for (int testLid : {2, 5, 10}) {
                DungeonLevel tl;
                if (tl.load(_vfs, testLid)) {
                    int tx, ty, td;
                    tl.findStartCell(tx, ty, td);
                    _renderer.onLevelLoaded(tl);
                    _renderer.renderView(tl, tx, ty, td, 0);
                    renderHud();
                    _video.savePpm(dumpDir + "/level" + std::to_string(testLid) + ".ppm");
                }
            }
            _renderer.onLevelLoaded(_level);

            // Overworld
            _player.outsideNode = 1; _player.outsideHeading = 0;
            renderOutside();
            _video.savePpm(dumpDir + "/overworld.ppm");

            // C++ DfaPlayer test on LOGOS.DFA (frame 80) and INTROA.DFA (frame 150)
            DfaPlayer auditDfa;
            if (auditDfa.open(_vfs, &_res, nullptr, "LOGOS.DFA")) {
                for (int i = 0; i < 80 && !auditDfa.isFinished(); ++i) auditDfa.stepFrame(_video);
                auditDfa.render(_video, nullptr);
                _video.savePpm(dumpDir + "/cpp_logos_f80.ppm");
                auditDfa.close();
            }
            if (auditDfa.open(_vfs, &_res, nullptr, "INTROA.DFA")) {
                for (int i = 0; i < 150 && !auditDfa.isFinished(); ++i) auditDfa.stepFrame(_video);
                auditDfa.render(_video, nullptr);
                _video.savePpm(dumpDir + "/cpp_introa_f150.ppm");
                auditDfa.close();
            }
        }
    }

    std::string s122 = _res.getString(122);
    std::printf("  RES.000[122]: \"%s\"\n", s122.c_str());
    std::printf("  Loc hero.prompt: \"%s\"\n", _loc.fmt("hero.prompt", {"Tarek"}).c_str());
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
    std::string s = _res.getString(static_cast<uint16_t>(0x02FC + itemId));
    return s.empty() ? ("Item #" + std::to_string(itemId)) : s;
}

std::string Game::spellName(int bookIdx) {
    if (bookIdx < 0 || bookIdx >= 24) return "Spell";
    std::string s = _res.getString(static_cast<uint16_t>(0x028D + bookIdx));
    return s.empty() ? _loc.tr("spell." + std::to_string(bookIdx % 3)) : s;
}

int Game::totalCarryWeight() const {
    int total = 0;
    if (_player.equippedWeapon >= 0 && _player.equippedWeapon < 250) total += RpgTables::ITEM_WEIGHT[_player.equippedWeapon];
    if (_player.equippedArmor >= 0 && _player.equippedArmor < 250) total += RpgTables::ITEM_WEIGHT[_player.equippedArmor];
    if (_player.equippedAmulet >= 0 && _player.equippedAmulet < 250) total += RpgTables::ITEM_WEIGHT[_player.equippedAmulet];
    for (uint16_t id : _player.inventory) {
        if (id < 250) total += RpgTables::ITEM_WEIGHT[id];
    }
    for (const auto& kv : _player.containerContents) {
        for (uint16_t id : kv.second) {
            if (id < 250) total += RpgTables::ITEM_WEIGHT[id];
        }
    }
    return total;
}

int Game::exertionPenalty() const {
    // Exact ANVIL.EXE 0x1d07b..0x1d0d5: exertionPoints / (stamina * 25) reduces Agility & Strength
    if (_exertionPoints <= 0) return 0;
    int divisor = std::max(1, _player.stamina * 25);
    int rawPen = _exertionPoints / divisor;
    int maxPen = std::max(0, std::min(_player.strength, _player.agility) - 1);
    return std::min(rawPen, maxPen);
}

int Game::effectiveStrength() const {
    int v = _player.strength;
    if (_player.equippedAmulet == 0x97 || _player.equippedAmulet == 0xA1) v += 1;
    else if (_player.equippedAmulet == 0x98) v += 2;
    if (_player.strengthBuffMs > 0) v += 4;
    return std::max(1, v - exertionPenalty());
}

int Game::effectiveStamina() const {
    int v = _player.stamina;
    if (_player.equippedAmulet == 0x99 || _player.equippedAmulet == 0xA1) v += 1;
    else if (_player.equippedAmulet == 0x9A) v += 2;
    if (_player.staminaBuffMs > 0) v += 4;
    return v;
}

int Game::effectiveAgility() const {
    int v = _player.agility;
    if (_player.equippedAmulet == 0x9B) v += 1;
    else if (_player.equippedAmulet == 0x9C) v += 2;
    if (_player.agilityBuffMs > 0) v += 4;
    return std::max(1, v - exertionPenalty());
}

int Game::effectivePower() const {
    int v = _player.power;
    if (_player.equippedAmulet == 0x9D) v += 1;
    else if (_player.equippedAmulet == 0x9E) v += 2;
    return v;
}

int Game::effectiveAC() const {
    int ac = (_player.equippedArmor >= 0 && _player.equippedArmor < 8) ? RpgTables::ARMOR_AC[_player.equippedArmor] : 0;
    if (_player.graniteWardMs > 0) ac += 6;
    if (_player.equippedAmulet == 0x9F) ac += 4; // Amulet of Protection
    return ac;
}

bool Game::hasItemAnywhere(uint16_t itemId) const {
    if (_player.equippedWeapon == static_cast<int16_t>(itemId) ||
        _player.equippedArmor == static_cast<int16_t>(itemId) ||
        _player.equippedAmulet == static_cast<int16_t>(itemId) ||
        _heldItem == static_cast<int16_t>(itemId)) return true;
    if (std::find(_player.inventory.begin(), _player.inventory.end(), itemId) != _player.inventory.end()) return true;
    for (const auto& kv : _player.containerContents) {
        if (std::find(kv.second.begin(), kv.second.end(), itemId) != kv.second.end()) return true;
    }
    return false;
}

void Game::openScrollReader(uint16_t itemId, GameMode returnMode) {
    _scrollReaderIsPlaque = false;
    _scrollReaderIllustFrame = -1;
    _scrollReaderReturnMode = returnMode;
    if (itemId >= 0x44 && itemId <= 0x51) {
        int idx = static_cast<int>(itemId - 0x44);
        _scrollReaderIllustFrame = idx; // RES.001[223] frame 0..13 (ANVIL.EXE 0x325eb)
        _scrollReaderText = _res.getString(static_cast<uint16_t>(0x023C + idx));
    } else if (itemId >= 0x52 && itemId <= 0x6A) {
        _scrollReaderText = _res.getString(static_cast<uint16_t>(0x017A + itemId));
    } else {
        _scrollReaderText = _res.getString(static_cast<uint16_t>(0x03F8 + itemId));
    }
    if (_scrollReaderText.empty()) _scrollReaderText = itemName(itemId);
    _mode = GameMode::ScrollReader;
}

void Game::openPlaqueReader(uint16_t textResIdx, GameMode returnMode) {
    _scrollReaderIsPlaque = true;
    _scrollReaderIllustFrame = -1;
    _scrollReaderReturnMode = returnMode;
    _scrollReaderText = _res.getString(textResIdx);
    _mode = GameMode::ScrollReader;
}

void Game::addJournalEntry(int id) {
    if (id <= 0) return;
    if (std::find(_player.journal.begin(), _player.journal.end(), id) == _player.journal.end()) {
        _player.journal.push_back(id);
        std::string txt = _res.getString(static_cast<uint16_t>(0x02A7 + id));
        if (!txt.empty()) logMessage("Journal: " + txt.substr(0, 36));
    }
}

void Game::startIntroSequence() {
    playCutscene({"logos.dfa", "introa.dfa", "introb.dfa", "introc.dfa", "introd.dfa",
                  "introe.dfa", "introf.dfa", "introh.dfa", "introi.dfa"}, GameMode::TitleMenu);
}

void Game::playCutscene(const std::vector<std::string>& files, GameMode nextMode) {
    _cutsceneQueue = files;
    _cutsceneIdx = 0;
    _cutsceneNextMode = nextMode;
    _mode = GameMode::Intro;
    advanceCutscene();
}

void Game::advanceCutscene() {
    _dfa.close();
    while (_cutsceneIdx < _cutsceneQueue.size()) {
        std::string f = _cutsceneQueue[_cutsceneIdx++];
        if (_dfa.open(_vfs, &_res, &_audio, f)) {
            _dfaStartTick = sysGetTicksMs();
            _dfa.stepFrame(_video);
            return;
        }
    }
    _audio.stopAllPcm();

    // Apply any deferred overworld or dungeon transition after travel DFA finishes
    if (_pendingDungeonLvl >= 0) {
        int lid = _pendingDungeonLvl;
        _pendingDungeonLvl = -1;
        if (lid == _player.levelId) {
            // Intra-level stairs (e.g. s00001.dfa): keep current level state, just move player & restore palette
            _player.x = _pendingDungeonX & aod::MAP_MASK;
            _player.y = _pendingDungeonY & aod::MAP_MASK;
            _player.dir = _pendingDungeonDir & 3;
            _stepping = false;
            _stepPhase = 0;
            _mode = GameMode::Dungeon;
            _renderer.onLevelLoaded(_level);
        } else {
            enterLevel(lid, _pendingDungeonX, _pendingDungeonY, _pendingDungeonDir);
        }
        return;
    }
    if (_pendingOutsideNode >= 0) {
        _player.outsideNode = _pendingOutsideNode;
        if (_pendingOutsideHeading >= 0) _player.outsideHeading = _pendingOutsideHeading;
        _pendingOutsideNode = -1;
        _pendingOutsideHeading = -1;
    }

    _mode = _cutsceneNextMode;
    applyUiPalette();
    if (_mode == GameMode::TitleMenu) {
        playMusic(aod::MUSIC_TITLE_THEME);
    } else if (_mode == GameMode::Dungeon) {
        _renderer.onLevelLoaded(_level);
    }
}

void Game::readHeroPresetStats(int heroIdx, int& str, int& sta, int& agi, int& pwr, int mode) {
    // Exact ANVIL.EXE 0x29e88..0x29ea8: RES.000[1] stores 5 heroes * 8 bytes (mode 0 = preset [0..3], mode 1 = custom_base [4..7])
    int h = std::clamp(heroIdx, 0, 4);
    int off = h * 8 + (mode ? 4 : 0);
    if (const auto* data = _res.get(0, 1); data && data->size() >= static_cast<size_t>(off + 4)) {
        str = (*data)[off + 0];
        sta = (*data)[off + 1];
        agi = (*data)[off + 2];
        pwr = (*data)[off + 3];
        return;
    }
    str = 8; sta = 7; agi = 4; pwr = 1;
}

void Game::startNewGame(int heroIdx) {
    _player = PlayerState{};
    _player.heroIndex = std::clamp(heroIdx, 0, 4);
    if (_heroCustomizeMode && !_heroCustomName.empty()) {
        _player.name = _heroCustomName;
    } else {
        _player.name = _res.getString(static_cast<uint16_t>(733 + _player.heroIndex));
        if (_player.name.empty()) _player.name = HERO_NAMES[_player.heroIndex];
    }
    if (_heroCustomizeMode && _heroBonusPoints == 0) {
        _player.strength = _heroCustomStats[0];
        _player.stamina  = _heroCustomStats[1];
        _player.agility  = _heroCustomStats[2];
        _player.power    = _heroCustomStats[3];
    } else {
        readHeroPresetStats(_player.heroIndex, _player.strength, _player.stamina, _player.agility, _player.power, 0);
    }
    _heroDetailOpen = false;
    _heroCustomizeMode = false;
    _heroCustomName.clear();
    _openContainerId = -1;
    _player.maxHp = _player.hp = (_player.strength + _player.stamina) * 10; // ANVIL.EXE 0x29119
    _player.maxSp = _player.sp = _player.power * 100;                       // ANVIL.EXE 0x2915d
    _player.weaponSkills.fill(1); // ANVIL.EXE 0x29153
    _player.magicSchools.fill(1); // ANVIL.EXE 0x2913f
    // Exact ANVIL.EXE 0x290e2..0x29114: new game starts with empty hands & empty inventory (matching DOSBox 08_check & 12_inventory!)
    _player.equippedWeapon = -1;
    _player.equippedArmor = -1;
    _player.inventory.clear();
    _player.knownSpells.fill(false);
    _player.knownSpells[0] = true;
    _player.knownSpells[1] = true;
    _player.knownSpells[2] = true;
    _player.selectedSpellBookIdx = -1; // Start with empty spell hand (matching DOSBox 08_check.png)
    addJournalEntry(732 - 0x02A7); // Initial palace historians' journal entry (RES.000[732])

    _log.clear();
    _levelCache.clear();
    _level.levelId = -1;
    logMessage(_loc.fmt("log.welcome", {_player.name}));
    enterLevel(0, 14, 10, 0); // Grand Palace Halls starting cell facing North toward double doors
}

void Game::enterLevel(int lid, int x, int y, int dir) {
    // Persist current floor's state (dead monsters, opened doors, flipped switches, looted chests)
    if (_level.levelId >= 0 && _level.levelId != lid) {
        _levelCache[_level.levelId] = _level;
    }
    auto it = _levelCache.find(lid);
    if (it != _levelCache.end()) {
        _level = it->second;
    } else if (!_level.load(_vfs, lid)) {
        logMessage(_loc.fmt("log.level_fail", {std::to_string(lid)}));
        return;
    } else {
        initLevelNpcs();
    }
    _player.levelId = lid;
    if (x < 0 || y < 0) {
        _level.findStartCell(_player.x, _player.y, _player.dir);
    } else {
        _player.x = x & aod::MAP_MASK;
        _player.y = y & aod::MAP_MASK;
        _player.dir = (dir >= 0) ? (dir & 3) : 0;
    }
    _stepping = false;
    _turning = false;
    _stepPhase = 0;
    _projectiles.clear();
    _renderer.onLevelLoaded(_level);
    _mode = GameMode::Dungeon;
    // Exact ANVIL.EXE 0x18500..0x18519: GM track = 34 + LEVEL_MUSIC[levelId]
    int8_t trk = RpgTables::LEVEL_MUSIC[lid % 32];
    if (trk >= 0) playMusic(static_cast<uint16_t>(34 + trk));
    logMessage(_loc.fmt("log.enter_level", {std::to_string(lid), std::to_string(_level.tilesetId)}));
}

void Game::playSfx(uint16_t res009Index) {
    if (const auto* pcm = _res.get(9, res009Index)) {
        _audio.playPcm(pcm->data(), pcm->size(), false, 0.9f, res009Index);
    }
}

void Game::playSfxAt(uint16_t res009Index, int srcX, int srcY) {
    // Exact ANVIL.EXE 0x186f4 + obj2.bin @ 0x652a8 distance-attenuated 3D SFX (Manhattan dist 0..4, >=5 silent)
    static constexpr float DIST_VOL[5] = {0.9f, 0.9f, 0.675f, 0.45f, 0.225f};
    int dist = std::abs(_player.x - (srcX & aod::MAP_MASK)) + std::abs(_player.y - (srcY & aod::MAP_MASK));
    if (dist >= 5) return;
    if (const auto* pcm = _res.get(9, res009Index)) {
        _audio.playPcm(pcm->data(), pcm->size(), false, DIST_VOL[dist], res009Index);
    }
}

void Game::playSpeech(uint16_t res007Index) {
    if (const auto* pcm = _res.get(7, res007Index)) {
        _audio.playSpeech(pcm->data(), pcm->size(), 1.0f);
    }
}

void Game::playMusic(uint16_t res008Index) {
    const auto* hmp = _res.get(8, res008Index);
    if (!hmp && res008Index >= 34) hmp = _res.get(8, static_cast<uint16_t>(res008Index - 34));
    if (hmp) _audio.playHmp(hmp->data(), hmp->size(), true);
}

void Game::logMessage(const std::string& msg) {
    _log.push_back(msg);
    while (_log.size() > 3) _log.pop_front();
    _toastTimerMs = 3200;
}

void Game::useStairs(const Thing& t) {
    // Exact ANVIL.EXE 0x20d2c..0x20de0 Stairs transition:
    // destX = (w1 >> 8) & aod::MAP_MASK, destY = w1 & aod::MAP_MASK, destLvl = w2 & 31, preserving player_.dir.
    // Plays s%02d%02d.dfa (inter-level) or s%02d%02d%d.dfa (intra-level, variant = (flags>>4)&1).
    int destX = (t.w1 >> 8) & aod::MAP_MASK;
    int destY = t.w1 & aod::MAP_MASK;
    int destLvl = (t.w1 != 0 || t.w2 != 0) ? (static_cast<int>(t.w2) % 32) : ((_player.levelId + 1) % 32);
    int curLvl = _player.levelId;
    _stepping = false;
    _stepPhase = 0;
    logMessage(_loc.tr("log.stairs"));

    char dfaName[32];
    if (curLvl != destLvl) {
        std::snprintf(dfaName, sizeof(dfaName), "s%02d%02d.dfa", curLvl, destLvl);
    } else {
        int variant = (t.flags >> 4) & 1;
        std::snprintf(dfaName, sizeof(dfaName), "s%02d%02d%d.dfa", curLvl, curLvl, variant);
    }

    _pendingDungeonLvl = destLvl;
    _pendingDungeonX = destX;
    _pendingDungeonY = destY;
    _pendingDungeonDir = _player.dir;

    if (_vfs.exists(dfaName)) {
        playCutscene({dfaName}, GameMode::Dungeon);
        return;
    }
    // Fallback if no matching stairs DFA exists
    _pendingDungeonLvl = -1;
    playSfx(aod::SFX_DOOR_SLIDE);
    if (destLvl != curLvl) {
        enterLevel(destLvl, destX, destY, _player.dir);
    } else {
        _player.x = destX;
        _player.y = destY;
    }
}

bool Game::useDungeonExit(const Thing& t) {
    // Exact ANVIL.EXE 0x20a58..0x20d25 Dungeon Exit (runtime type 0x19 = Thing::TYPE_STAIRS, w1 > 0)
    if (t.type != Thing::TYPE_STAIRS || t.w1 == 0) return false;
    _stepping = false;
    _stepPhase = 0;

    // 4 special inter-dungeon exits (0x20a74..0x20c08)
    auto startInterDungeon = [&](const char* dfaName, int destLvl, int dx, int dy) {
        _pendingDungeonLvl = destLvl;
        _pendingDungeonX = dx;
        _pendingDungeonY = dy;
        _pendingDungeonDir = _player.dir;
        if (_vfs.exists(dfaName)) {
            playCutscene({dfaName}, GameMode::Dungeon);
        } else {
            _pendingDungeonLvl = -1;
            enterLevel(destLvl, dx, dy, _player.dir);
        }
    };
    if (_player.levelId == 6 && t.x == 24 && t.y == 0) { startInterDungeon("wtr2ship.dfa", 8, 32, 46); return true; }
    if (_player.levelId == 8 && t.x == 32 && t.y == 47) { startInterDungeon("ship2wtr.dfa", 6, 24, 1); return true; }
    if (_player.levelId == 11 && t.x == 56 && t.y == 17) { startInterDungeon("tm2cd.dfa", 13, 4, 35); return true; }
    if (_player.levelId == 13 && t.x == 4 && t.y == 36) { startInterDungeon("cd2tm.dfa", 11, 56, 18); return true; }

    // Generic Dungeon-to-Overworld exit (0x20c09..0x20d25):
    // node = w1 & 0xFF, heading = 4 (if 0x46), 10 (if 0x52), else (dir & 3) * 4; DFA = zz%c%02d.dfa
    if (_level.levelId >= 0) _levelCache[_level.levelId] = _level;
    int node = t.w1 & 0xFF;
    int heading = (node == 0x46) ? 4 : ((node == 0x52) ? 10 : ((_player.dir & 3) * 4));
    static constexpr char DIR_HEX[4] = {'0', '4', '8', 'C'};
    char dfaName[32];
    std::snprintf(dfaName, sizeof(dfaName), "zz%c%02d.dfa", DIR_HEX[_player.dir & 3], node);

    _pendingOutsideNode = node;
    _pendingOutsideHeading = heading;
    if (_vfs.exists(dfaName)) {
        playCutscene({dfaName}, GameMode::Outside);
    } else {
        _player.outsideNode = node;
        _player.outsideHeading = heading;
        _pendingOutsideNode = -1;
        _pendingOutsideHeading = -1;
        _mode = GameMode::Outside;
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
        _stepping = false;
        _stepPhase = 0;
        _pendingDungeonLvl = 3;
        _pendingDungeonX = 34;
        _pendingDungeonY = 11;
        _pendingDungeonDir = 3;
        if (_vfs.exists("tokeep.dfa")) {
            playCutscene({"tokeep.dfa"}, GameMode::Dungeon);
        } else {
            _pendingDungeonLvl = -1;
            enterLevel(3, 34, 11, 3);
        }
        return true;
    }
    if (t.resId == makeResId(3, 0xC0)) {
        _stepping = false;
        _stepPhase = 0;
        _pendingOutsideNode = 36;
        _pendingOutsideHeading = 8;
        if (_vfs.exists("zz836.dfa")) {
            playCutscene({"zz836.dfa"}, GameMode::Outside);
        } else {
            _player.outsideNode = 36;
            _player.outsideHeading = 8;
            _pendingOutsideNode = -1;
            _mode = GameMode::Outside;
        }
        return true;
    }
    if (t.resId == makeResId(3, 0x7A)) {
        _stepping = false;
        _stepPhase = 0;
        _pendingOutsideNode = 70;
        _pendingOutsideHeading = 8;
        if (_vfs.exists("wl2ped.dfa")) {
            playCutscene({"wl2ped.dfa"}, GameMode::Outside);
        } else {
            _player.outsideNode = 70;
            _player.outsideHeading = 8;
            _pendingOutsideNode = -1;
            _mode = GameMode::Outside;
        }
        return true;
    }
    return false;
}

void Game::tryMove(int fwdStep, int rightStep) {
    if (_stepping || _turning) return;
    int dx = fwdStep * DIR_DX[_player.dir] + rightStep * DIR_DX[(_player.dir + 1) & 3];
    int dy = fwdStep * DIR_DY[_player.dir] + rightStep * DIR_DY[(_player.dir + 1) & 3];
    int nx = (_player.x + dx) & aod::MAP_MASK;
    int ny = (_player.y + dy) & aod::MAP_MASK;

    if (!_level.isWalkable(nx, ny)) {
        uint16_t cur = _level.headAt(nx, ny);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            if (_level.things[cur].type == Thing::TYPE_DOOR && _level.things[cur].state == 0) {
                logMessage(_loc.tr("log.door_closed"));
                return;
            }
            if (_level.things[cur].type == Thing::TYPE_MONSTER && _level.things[cur].state == 0) {
                logMessage(_loc.tr("log.monster_blocks"));
                return;
            }
            cur = _level.things[cur].next;
        }
        return;
    }

    // Trigger floor transition / stairs / warp video immediately before any cell-advancing animation
    if (checkStairsAt(nx, ny)) {
        return;
    }

    if (fwdStep > 0 && rightStep == 0) {
        _stepping = true;
        _stepBack = false;
        _stepPhase = 1;
        _stepTimerMs = 0;
        _stepDestX = nx;
        _stepDestY = ny;
    } else if (fwdStep < 0 && rightStep == 0) {
        int ox = _player.x, oy = _player.y;
        _player.x = nx;
        _player.y = ny;
        _stepping = true;
        _stepBack = true;
        _stepPhase = 3;
        _stepTimerMs = 0;
        _stepDestX = nx;
        _stepDestY = ny;
        _triggerVm.onCellLeft(ox, oy);
        _triggerVm.onCellEntered(_player.x, _player.y);
    } else {
        int ox = _player.x, oy = _player.y;
        _player.x = nx;
        _player.y = ny;
        _triggerVm.onCellLeft(ox, oy);
        _triggerVm.onCellEntered(_player.x, _player.y);
    }
    // Note: ANVIL.EXE (0x16e20) plays no footstep SFX on normal movement
}

void Game::turn(int delta) {
    if (_stepping || _turning) return;
    int newDir = (_player.dir + delta) & 3;
    // ANVIL.EXE 0x16e20 -> 0x16d50:
    // Left turn (delta == -1): primary = old_dir, alt = new_dir, phases 0 -> 1 -> 2
    // Right turn (delta == +1): primary = new_dir, alt = old_dir, phases 2 -> 1 -> 0
    _turning = true;
    _turnStepIdx = 0;
    _turnTimerMs = 0;
    _turnFinalDir = newDir;
    if (delta < 0) {
        _turnPrimaryDir = _player.dir;
        _turnAltDir = newDir;
        _turnPhases[0] = 0; _turnPhases[1] = 1; _turnPhases[2] = 2;
    } else {
        _turnPrimaryDir = newDir;
        _turnAltDir = _player.dir;
        _turnPhases[0] = 2; _turnPhases[1] = 1; _turnPhases[2] = 0;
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
    uint16_t cur = _level.headAt(x, y);
    while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
        const auto& t = _level.things[cur];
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
    int fx = (_player.x + DIR_DX[_player.dir]) & aod::MAP_MASK;
    int fy = (_player.y + DIR_DY[_player.dir]) & aod::MAP_MASK;

    // 1. Check stairs / floor portals directly ahead first
    if (checkStairsAt(fx, fy)) return;

    // 2. Check chest prop (exact ANVIL.EXE 0x17c09..0x17c22: ONLY RES.003[0x70..0x74], propId 3..7!) or loose items on (fx, fy)
    {
        bool foundChest = false;
        bool openedChest = false;
        int pickedCount = 0;
        std::string lastPicked;
        uint16_t cur = _level.headAt(fx, fy);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            auto& t = _level.things[cur];
            uint16_t nxt = t.next;
            if (t.type == Thing::TYPE_PROP) {
                // Wall Plaque / Inscription prop (ANVIL.EXE 0x34738 -> 0x34144)
                if (t.param >= 0x01CC && t.param <= 0x01E4) {
                    playSfx(aod::SFX_UI_CLICK);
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
                _player.inventory.push_back(t.param);
                lastPicked = itemName(t.param);
                _level.unlinkThing(cur);
                t.type = Thing::TYPE_FREE;
                ++pickedCount;
            }
            cur = nxt;
        }
        if (foundChest || pickedCount > 0) {
            if (openedChest) playSfx(aod::SFX_CHEST_OPEN); // Exact ANVIL.EXE 0x1a030: RES.009[0x120] chest open SFX
            else if (pickedCount > 0) playSfx(aod::SFX_ITEM_PICKUP); // item pickup SFX
            if (pickedCount > 1) {
                logMessage(_loc.fmt("log.chest_loot", {lastPicked + " (+" + std::to_string(pickedCount - 1) + ")"}));
            } else if (pickedCount == 1) {
                logMessage(_loc.fmt("log.pickup", {lastPicked}));
            } else if (foundChest) {
                // Exact ANVIL.EXE 0x19ff3..0x1a00b: play empty-chest monologue (32 on Level 11, else 3)
                _triggerVm.playHeroMonologue(_player.levelId == 11 ? 32 : 3);
                logMessage(_loc.tr("log.chest_empty"));
            }
            if (pickedCount > 0) _triggerVm.onCellLeft(fx, fy);
            return;
        }
    }

    for (auto [tx, ty] : std::initializer_list<std::pair<int,int>>{{_player.x, _player.y}, {fx, fy}}) {
        uint16_t cur = _level.headAt(tx, ty);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            auto& t = _level.things[cur];
            uint16_t nxt = t.next;
            if (t.type == Thing::TYPE_ITEM) {
                _player.inventory.push_back(t.param);
                _level.unlinkThing(cur);
                t.type = Thing::TYPE_FREE;
                logMessage(_loc.fmt("log.pickup", {itemName(t.param)}));
                playSfx(aod::SFX_ITEM_PICKUP); // ANVIL.EXE 0x19358: RES.009[2] item pickup/drop
                _triggerVm.onCellLeft(tx, ty);
                return;
            }
            if ((t.type == Thing::TYPE_DOOR || t.type == Thing::TYPE_ARCH) && tx == fx && ty == fy) {
                // ANVIL.EXE 0x65220: tileset-specific door SFX (+ 284)
                static constexpr uint8_t DOOR_SFX[24] = {10,12,12,13,9,43,13,10,13,10,10,9,13,9,12,9,10,10,9,9,9,9,9,10};
                t.state = (t.state == 0) ? 1 : 0;
                logMessage(_loc.tr(t.state ? "log.door_opened" : "log.door_closed_act"));
                playSfx(static_cast<uint16_t>(284 + DOOR_SFX[_level.tilesetId % 24]));
                return;
            }
            if (t.type == Thing::TYPE_SWITCH && tx == fx && ty == fy) {
                // ANVIL.EXE 0x65209: tileset-specific switch SFX (+ 284)
                static constexpr uint8_t SWITCH_SFX[24] = {19,1,19,2,19,19,19,18,1,19,1,19,1,1,19,19,19,1,18,19,19,19,19,10};
                if (!(t.flags & 0x01)) {
                    _triggerVm.playHeroMonologue(1);
                    return;
                }
                if (t.state == 0) {
                    t.state = 1;
                    t.resId++;
                    logMessage(_loc.tr("log.switch"));
                    playSfx(static_cast<uint16_t>(284 + SWITCH_SFX[_level.tilesetId % 24]));
                    _triggerVm.execTrigger((t.param >> 8) & 0xFF);
                } else {
                    t.state = 0;
                    t.resId--;
                    logMessage(_loc.tr("log.switch"));
                    playSfx(static_cast<uint16_t>(284 + SWITCH_SFX[_level.tilesetId % 24]));
                    _triggerVm.execTrigger(t.param & 0xFF);
                }
                return;
            }
            if (t.type == Thing::TYPE_KEYHOLE && tx == fx && ty == fy) {
                if (t.flags & 0x01) {
                    uint16_t reqKey = t.param;
                    if (_scriptHost.hasOrTakeItem(reqKey, true)) {
                        logMessage("Used " + itemName(reqKey) + " in keyhole.");
                        playSfx(318); // ANVIL.EXE 0x20fec: RES.009[0x13e] unlock SFX
                        _triggerVm.execTrigger(static_cast<int>(t.aux));
                    } else {
                        logMessage("Needs key: " + itemName(reqKey));
                        _triggerVm.playHeroMonologue(5);
                    }
                    return;
                }
            }
            if (t.type == Thing::TYPE_NPC && tx == fx && ty == fy) {
                // Exact ANVIL.EXE 0x1e144: NPC monsterType = resId_index - 0x32 -> encounterId
                int npcId = (t.param < _level.monsters.size()) ? static_cast<int>(_level.monsters[t.param].monsterType) : static_cast<int>(t.param);
                int encId = std::clamp<int>(npcId, 0, std::max(0, static_cast<int>(_anvilDat.encounters.size()) - 1));
                _dialogueQueue.clear();
                _dialogueNpcText.clear();
                _dialoguePlayerText.clear();
                _dialogueSlidingTopic.clear();
                _dialogueSpeaking = false;
                _dialoguePendingExit = false;
                if (encId >= 0 && _encounterVm.startEncounter(encId)) {
                    _mode = GameMode::Dialogue;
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
                if (t.resId == makeResId(aod::RES_SPRITES, aod::PROP_SHRINE_ELEM)) {
                    if (t.param & 0x0100u) {
                        logMessage("The shrine has already been activated.");
                        return;
                    }
                    int reqItem = static_cast<int>(t.param & 0xFFu) - 6 + 0x1D;
                    if (reqItem >= 0x1D && reqItem <= 0x2B && _scriptHost.hasOrTakeItem(static_cast<uint16_t>(reqItem), true)) {
                        t.param |= 0x0100u;
                        playSfx(aod::SFX_SHRINE); // ANVIL.EXE 0x21ad8: RES.009[0x185] shrine activation SFX
                        logMessage("Placed " + itemName(static_cast<uint16_t>(reqItem)) + " on the shrine.");
                    } else {
                        _triggerVm.playHeroMonologue(4);
                    }
                    return;
                }
                // Exact ANVIL.EXE 0x21810 Relic Pedestal & 0x1a70e..0x1a8b5 Mana/Healing Fountains (RES.003[0x9E] / [0x9F])
                if (t.resId == makeResId(aod::RES_SPRITES, aod::PROP_FOUNTAIN_MANA) || t.resId == makeResId(aod::RES_SPRITES, aod::PROP_FOUNTAIN_HEAL)) {
                    uint16_t baseItem = (t.resId == makeResId(aod::RES_SPRITES, aod::PROP_FOUNTAIN_MANA)) ? 0xA9 : 0xAB;
                    for (uint16_t cand = baseItem; cand <= baseItem + 1; ++cand) {
                        if (_scriptHost.hasOrTakeItem(cand, true)) {
                            t.frame = static_cast<uint8_t>((cand - baseItem) + 1);
                            playSfx(aod::SFX_PEDESTAL); // ANVIL.EXE 0x218d5: RES.009[0x134]
                            logMessage("Placed " + itemName(cand) + " on the pedestal.");
                            return;
                        }
                    }
                    // Drink from Mana Fountain (0x9E) or Healing Fountain (0x9F) (ANVIL.EXE 0x1a70e..0x1a8b5)
                    if (t.state == 0) {
                        bool isMana = (t.resId == makeResId(aod::RES_SPRITES, aod::PROP_FOUNTAIN_MANA));
                        t.state = 2; // full restore animation sequence
                        t.frame = isMana ? 11 : 1;
                        playSfx(aod::SFX_SHRINE);
                        logMessage(isMana ? "You drink from the mana fountain." : "You drink from the healing fountain.");
                        return;
                    }
                }
            }
            if (t.type == Thing::TYPE_CONTAINER && tx == fx && ty == fy) {
                if (t.state == 0) {
                    t.state = 1;
                    uint16_t loot = static_cast<uint16_t>(1 + (t.param % 20));
                    _player.inventory.push_back(loot);
                    logMessage(_loc.fmt("log.chest_loot", {itemName(loot)}));
                    playSfx(aod::SFX_PEDESTAL); // ANVIL.EXE 0x218d5: RES.009[0x134] chest open SFX
                } else {
                    logMessage(_loc.tr("log.chest_empty"));
                }
                return;
            }
            cur = nxt;
        }
    }
    logMessage(_loc.tr("log.nothing_happens"));
}

void Game::dropMonsterLoot(MonsterInstance& m, int x, int y) {
    for (uint16_t itemId : m.lootItems) {
        int idx = _level.allocThing();
        if (idx >= 0) {
            _level.things[idx].type = Thing::TYPE_ITEM;
            _level.things[idx].param = itemId;
            _level.things[idx].flags = 0x03;
            _level.things[idx].weight = (itemId < 250) ? RpgTables::ITEM_WEIGHT[itemId] : 1;
            _level.things[idx].resId = makeResId(6, static_cast<uint16_t>(aod::ITEM_RES_BASE + itemId));
            _level.linkThing(idx, x, y);
        }
    }
    m.lootItems.clear();
}

void Game::damageMonster(int monsterIdx, int dmg, const std::string& hitMsgPrefix) {
    if (monsterIdx < 0 || static_cast<size_t>(monsterIdx) >= _level.monsters.size()) return;
    auto& m = _level.monsters[monsterIdx];
    if (!m.active || m.isNpc || m.thingIdx >= DungeonLevel::MAX_THINGS) return;
    auto& t = _level.things[m.thingIdx];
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
        if (t.resId == makeResId(3, 0x4A) && _anvilDat.vars.size() > 0x4E) {
            _anvilDat.vars[0x4E] = 1;
        }
        if (hitMsgPrefix.empty()) logMessage(_loc.fmt("log.hit_slain", {std::to_string(dmg)}));
        else logMessage(_loc.fmt("log.spell_slain", {hitMsgPrefix, std::to_string(dmg)}));
        playSfx(static_cast<uint16_t>(3 + (m.monsterType % 46) * 6 + 4)); // monster death SFX
    } else {
        m.animState = 2; // Exact ANVIL.EXE AnimScript state 2 = Hurt flinch
        m.animStep = 0;
        m.animTimerMs = 0;
        m.lastAttackMs = sysGetTicksMs(); // Brief stagger on hit
        if (hitMsgPrefix.empty()) logMessage(_loc.fmt("log.hit_remain", {std::to_string(dmg), std::to_string(m.hp)}));
        else logMessage(_loc.fmt("log.spell_hit", {hitMsgPrefix, std::to_string(dmg), std::to_string(m.hp)}));
        playSfx(static_cast<uint16_t>(3 + (m.monsterType % 46) * 6 + 3)); // monster hurt SFX
    }
}

void Game::meleeAttack() {
    if (_swingActive) return; // Respect weapon swing cooldown (ANVIL.EXE 0x33ec0)

    // Crossbow (0x0C) consumes 1 Crossbow Bolt (0x1C) per shot
    if (_player.equippedWeapon == 0x0C) {
        if (!_scriptHost.hasOrTakeItem(0x1C, true)) {
            logMessage("Out of crossbow bolts!");
            playSfx(aod::SFX_UI_CLICK);
            return;
        }
    }

    // Select exact ANVIL.EXE 0x69508 first-person weapon swing animation from RES.006[10..33]
    int wIdx = -1;
    if (_player.equippedWeapon >= 0x08 && _player.equippedWeapon <= 0x1B) wIdx = _player.equippedWeapon - 0x08;
    else if (_player.equippedWeapon == 0xC2) wIdx = 20;

    uint16_t animIdx = 31; // Unarmed fist swing (RES.006[31])
    if (wIdx >= 0 && wIdx < 21) {
        const auto& sa = RpgTables::WEAPON_SWING_ANIM[wIdx];
        int cnt = std::max<int>(1, sa.count);
        animIdx = static_cast<uint16_t>(10 + sa.base + (std::rand() % cnt));
    }
    _swingResId = makeResId(6, animIdx);
    _swingNumFrames = 5;
    if (const D3GR* gr = _renderer.getD3GR(_swingResId)) {
        if (gr->numFrames() > 0) _swingNumFrames = gr->numFrames();
    }
    _swingActive = true;
    _swingImpactDone = false;
    _swingFrame = 0;
    _swingTimerMs = 0;
    _attackFlashMs = 280;
    // Exact ANVIL.EXE 0x33d34..0x33d59: weapon swing adds exertion based on weapon weight
    int wWt = (_player.equippedWeapon >= 0 && _player.equippedWeapon < 250)
                  ? RpgTables::ITEM_WEIGHT[_player.equippedWeapon] : 4;
    _exertionPoints = std::min(5000, _exertionPoints + wWt + 8);
    _exertionDecayMs = 5000;
    playSfx(aod::SFX_MELEE_SWING); // ANVIL.EXE 0x1f672: RES.009[0x18e] melee swing SFX
}

void Game::resolveMeleeHit() {
    int wIdx = -1;
    if (_player.equippedWeapon >= 0x08 && _player.equippedWeapon <= 0x1B) wIdx = _player.equippedWeapon - 0x08;
    else if (_player.equippedWeapon == 0xC2) wIdx = 20;
    int skillIdx = (wIdx >= 0 && wIdx < 21) ? RpgTables::WEAPON_SKILL[wIdx] : 0;
    int maxRange = (skillIdx == 1) ? 4 : 1; // Ranged weapons hit up to 4 cells ahead

    // Spell-casting legendary weapons (ANVIL.EXE RES.000[0x03F8 + id]):
    // 0x10 Staff of Lightning Wild -> Roaring Column (18), 0x19 SkullScreamer -> Laughing Skull (16),
    // 0x1A Inferno / 0x1B SoulWrought -> Unholy Conflagration (9)
    if (_player.equippedWeapon == 0x10) {
        castSpellById(18, _player.x, _player.y, _player.dir, false);
    } else if (_player.equippedWeapon == 0x19 && (std::rand() % 100) < 35) {
        castSpellById(16, _player.x, _player.y, _player.dir, false);
    } else if ((_player.equippedWeapon == 0x1A || _player.equippedWeapon == 0x1B) && (std::rand() % 100) < 40) {
        castSpellById(9, _player.x, _player.y, _player.dir, false);
    }

    for (int dist = 1; dist <= maxRange; ++dist) {
        int fx = (_player.x + DIR_DX[_player.dir] * dist) & aod::MAP_MASK;
        int fy = (_player.y + DIR_DY[_player.dir] * dist) & aod::MAP_MASK;
        uint8_t c = _level.cell(fx, fy);
        if (c != 0xFF && c != 0x02) break; // Blocked by wall

        bool blocked = false;
        uint16_t cur = _level.headAt(fx, fy);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            auto& t = _level.things[cur];
            if ((t.type == Thing::TYPE_ARCH && t.state == 0) ||
                (t.type == Thing::TYPE_DOOR && t.w1 == 0 && t.w2 == 0 && t.state == 0) ||
                (t.type == Thing::TYPE_SECRET_W1 && !(t.flags & 0x01))) {
                blocked = true;
            }
            if (t.type == Thing::TYPE_MONSTER && t.state == 0 && t.param < _level.monsters.size()) {
                // Exact ANVIL.EXE 0x33f7c..0x34055 damage formula: WEAPON_DMG + (Strength+Agility)/2 + skill*2
                int minD = (wIdx >= 0) ? RpgTables::WEAPON_DMG[wIdx].minDmg : 3;
                int maxD = (wIdx >= 0) ? RpgTables::WEAPON_DMG[wIdx].maxDmg : 7;
                if (maxD < minD) maxD = minD + 4;
                int baseRoll = minD + (std::rand() % (maxD - minD + 1));
                int statBonus = (effectiveStrength() + effectiveAgility()) / 2;
                int dmg = std::max(2, baseRoll + statBonus + _player.weaponSkills[skillIdx] * 2);
                if (_player.rageBuffMs > 0) dmg = (dmg * 3) / 2;
                // Apply exact ANVIL.EXE obj2.bin @ 0x657fc weapon-type resistance multiplier (tenths)
                uint16_t mType = _level.monsters[t.param].monsterType;
                if (mType < 50) {
                    int mult = RpgTables::MONSTER_RESIST[mType].wpn[std::clamp(skillIdx, 0, 3)];
                    dmg = (mult == 0) ? 0 : std::max(1, (dmg * mult) / 10);
                }

                _player.weaponXp += dmg;
                if (_player.weaponXp >= _player.weaponLevel * 50) {
                    _player.weaponLevel++;
                    _player.skillPoints += 2;
                    logMessage(_loc.fmt("log.wpn_level_up", {std::to_string(_player.weaponLevel)}));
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
    int power = (diceRoll > 0 ? diceRoll : 12) + RpgTables::SPELL_POWER[spellId] / 4 + _player.magicSchools[school] * 3;

    if (!isTrap) {
        uint16_t sfx = RpgTables::SPELL_CAST_SFX[spellId];
        playSfx(static_cast<uint16_t>(284 + (sfx > 0 ? sfx : 130))); // ANVIL.EXE 0x31282: 284 + SPELL_SFX
    }

    // Authentic ANVIL.EXE utility, buff, heal, and hold spells (RES.000[0x024B..0x0266])
    if (!isTrap) {
        uint32_t buffDur = static_cast<uint32_t>(45000 + _player.magicSchools[school] * 8000);
        if (spellId == 1) { // Granite Ward of Tempered Skin
            _player.graniteWardMs = buffDur;
            logMessage("Granite Ward hardens your skin (+6 AC).");
            return;
        } else if (spellId == 5) { // Shrouded Gale of Vengeful Winds (knockback + wind damage)
            int fx = (originX + DIR_DX[dir & 3]) & aod::MAP_MASK;
            int fy = (originY + DIR_DY[dir & 3]) & aod::MAP_MASK;
            int bx = (fx + DIR_DX[dir & 3]) & aod::MAP_MASK;
            int by = (fy + DIR_DY[dir & 3]) & aod::MAP_MASK;
            bool pushed = false;
            uint16_t cur = _level.headAt(fx, fy);
            while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
                auto& t = _level.things[cur];
                uint16_t nxt = t.next;
                if (t.type == Thing::TYPE_MONSTER && t.state == 0 && t.param < _level.monsters.size()) {
                    if (_level.isWalkable(bx, by) && !(bx == _player.x && by == _player.y)) {
                        _level.moveThing(cur, bx, by);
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
            if (_mode == GameMode::Outside && _player.outsideNode == 4 &&
                _anvilDat.vars.size() > 0x12 && _anvilDat.vars[0x0b] != 5) {
                _anvilDat.vars[0x0b] = 5;
                _anvilDat.vars[0x10] = 0x10;
                _anvilDat.vars[0x11] = 0x11;
                _anvilDat.vars[0x12] = 0x12;
                if (_vfs.exists("causeway.dfa")) {
                    playCutscene({"causeway.dfa"}, GameMode::Outside);
                }
                logMessage("The collapsed causeway rises whole once more!");
                return;
            }
            // In dungeons: clear collapsed rubble/barrier props directly ahead
            int fx = (originX + DIR_DX[dir & 3]) & aod::MAP_MASK;
            int fy = (originY + DIR_DY[dir & 3]) & aod::MAP_MASK;
            uint16_t cur = _level.headAt(fx, fy);
            bool mended = false;
            while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
                auto& t = _level.things[cur];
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
            power = 120 + _player.magicSchools[school] * 15;
        } else if (spellId == 11) { // Fire Haven
            _player.fireHavenMs = buffDur;
            logMessage("Fire Haven shields you from flames.");
            return;
        } else if (spellId == 12) { // Shackles of Ice (freezes monsters ahead for 8s)
            bool hitAny = false;
            for (int dist = 1; dist <= 3; ++dist) {
                int fx = (originX + DIR_DX[dir & 3] * dist) & aod::MAP_MASK;
                int fy = (originY + DIR_DY[dir & 3] * dist) & aod::MAP_MASK;
                uint16_t cur = _level.headAt(fx, fy);
                while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
                    auto& t = _level.things[cur];
                    if (t.type == Thing::TYPE_MONSTER && t.state == 0 && t.param < _level.monsters.size()) {
                        _level.monsters[t.param].frozenMs = 8000 + _player.magicSchools[school] * 1000;
                        hitAny = true;
                    }
                    cur = t.next;
                }
            }
            logMessage(hitAny ? "Shackles of Ice freeze your foe in place!" : "Shackles of Ice crackle harmlessly.");
            return;
        } else if (spellId == 13) { // Reflections of the Lake
            _player.reflectionsMs = buffDur;
            logMessage("Reflections of the Lake ward off magic.");
            return;
        } else if (spellId == 20 || spellId == 21) { // Blessed Weave / Heightened Flesh (Heal + Cure Poison)
            int heal = power + (spellId == 21 ? 25 : 10);
            _player.hp = std::min(_player.maxHp, _player.hp + heal);
            _player.poisoned = false;
            logMessage(_loc.fmt("log.heal", {std::to_string(heal)}));
            return;
        } else if (spellId == 23) { // Strength of Titans
            _player.strengthBuffMs = buffDur;
            logMessage("Strength of Titans surges through you (+4 Str)!");
            return;
        } else if (spellId == 24) { // Rage of Fallen Heroes
            _player.rageBuffMs = buffDur;
            logMessage("Rage of Fallen Heroes empowers your strikes!");
            return;
        } else if (spellId == 26) { // Dark Cloak of Shadow
            _player.shadowCloakMs = buffDur;
            logMessage("The Dark Cloak of Shadow conceals you.");
            return;
        } else if (spellId == 27) { // Soul Link
            _player.soulLinkMs = buffDur * 2;
            logMessage("Soul Link binds your spirit against death.");
            return;
        }
    }

    // Exact ANVIL.EXE 0x31199..0x3125f: spawn animated 3D spell projectile
    int bIdx = std::clamp(_player.selectedSpellBookIdx, 0, 23);
    std::string spName = spellName(bIdx);
    int tx = (originX + DIR_DX[dir & 3]) & aod::MAP_MASK;
    int ty = (originY + DIR_DY[dir & 3]) & aod::MAP_MASK;
    uint8_t c = _level.cell(tx, ty);
    if (c != 0xFF && c != 0x02) {
        if (!isTrap) logMessage(_loc.fmt("log.spell_empty", {spName}));
        return;
    }
    int tidx = _level.allocThing();
    if (tidx >= 0) {
        auto& pt = _level.things[tidx];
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
        _level.linkThing(tidx, tx, ty);
        ActiveProjectile proj;
        proj.thingIdx = tidx;
        proj.x = tx; proj.y = ty; proj.dir = dir & 3;
        proj.power = power;
        proj.school = school;
        proj.stepsLeft = 4;
        proj.isTrap = isTrap;
        proj.accumMs = 0;
        proj.spellName = spName;
        _projectiles.push_back(std::move(proj));
    }
}

void Game::updateProjectiles(uint32_t dtMs) {
    for (auto it = _projectiles.begin(); it != _projectiles.end(); ) {
        it->accumMs += dtMs;
        if (it->thingIdx >= 0 && it->thingIdx < DungeonLevel::MAX_THINGS) {
            _level.things[it->thingIdx].frame = static_cast<uint8_t>((it->accumMs / 60) & 7);
        }
        bool remove = false;
        // Check impact on current cell
        if (it->isTrap && it->x == _player.x && it->y == _player.y) {
            _scriptHost.damagePlayer(std::max(4, it->power / 2));
            logMessage("A trap spell strikes you!");
            remove = true;
        } else if (!it->isTrap) {
            uint16_t cur = _level.headAt(it->x, it->y);
            while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
                auto& t = _level.things[cur];
                if (t.type == Thing::TYPE_MONSTER && t.state == 0 && t.param < _level.monsters.size()) {
                    int spDmg = it->power;
                    uint16_t mType = _level.monsters[t.param].monsterType;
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
            int nx = (it->x + DIR_DX[it->dir]) & aod::MAP_MASK;
            int ny = (it->y + DIR_DY[it->dir]) & aod::MAP_MASK;
            uint8_t nc = _level.cell(nx, ny);
            if (it->stepsLeft <= 0 || (nc != 0xFF && nc != 0x02)) {
                remove = true;
            } else {
                it->x = nx; it->y = ny;
                if (it->thingIdx >= 0 && it->thingIdx < DungeonLevel::MAX_THINGS) {
                    _level.moveThing(static_cast<uint16_t>(it->thingIdx), nx, ny);
                }
            }
        }
        if (remove) {
            if (it->thingIdx >= 0 && it->thingIdx < DungeonLevel::MAX_THINGS) {
                _level.unlinkThing(static_cast<uint16_t>(it->thingIdx));
                _level.things[it->thingIdx].type = Thing::TYPE_FREE;
            }
            it = _projectiles.erase(it);
        } else {
            ++it;
        }
    }
}

void Game::castSpell() {
    if (_player.selectedSpellBookIdx < 0 || _player.selectedSpellBookIdx >= 24 ||
        !_player.knownSpells[_player.selectedSpellBookIdx]) {
        _player.selectedSpellBookIdx = -1;
        for (int i = 0; i < 24; ++i) {
            if (_player.knownSpells[i]) { _player.selectedSpellBookIdx = i; break; }
        }
    }
    if (_player.selectedSpellBookIdx < 0) {
        logMessage("No spells learned yet.");
        return;
    }
    int bIdx = std::clamp(_player.selectedSpellBookIdx, 0, 23);
    int spellId = RpgTables::BOOK_TO_SPELL[bIdx];
    int cost = std::max(1, static_cast<int>(RpgTables::SPELL_SP_COST[spellId]));
    if (_player.sp < cost) {
        logMessage(_loc.tr("log.no_sp"));
        return;
    }
    _player.sp -= cost;
    _player.magicXp += cost;
    if (_player.magicXp >= _player.magicLevel * 50) {
        _player.magicLevel++;
        _player.skillPoints += 2;
        logMessage("Magic level gained! Press L to allocate skills.");
    }
    castSpellById(spellId, _player.x, _player.y, _player.dir, false);
}

void Game::cycleSpellbook(int delta) {
    int cur = (_player.selectedSpellBookIdx >= 0 && _player.selectedSpellBookIdx < 24) ? _player.selectedSpellBookIdx : 0;
    bool hasAny = false;
    for (int i = 0; i < 24; ++i) if (_player.knownSpells[i]) { hasAny = true; break; }
    for (int step = 1; step <= 24; ++step) {
        int cand = (cur + delta * step + 240) % 24;
        if (!hasAny || _player.knownSpells[cand]) {
            _player.selectedSpellBookIdx = cand;
            return;
        }
    }
}

void Game::returnHeldItemToBag() {
    if (_heldItem >= 0) {
        _player.inventory.push_back(static_cast<uint16_t>(_heldItem));
        _heldItem = -1;
    }
    _invInfoText.clear();
}

void Game::dropItemToFloor(uint16_t itemId) {
    int tidx = _level.allocThing();
    if (tidx >= 0) {
        auto& it = _level.things[tidx];
        it.type = Thing::TYPE_ITEM;
        it.param = itemId;
        it.flags = 0x03;
        it.weight = (itemId < 250) ? RpgTables::ITEM_WEIGHT[itemId] : 1;
        it.resId = makeResId(6, static_cast<uint16_t>(aod::ITEM_RES_BASE + itemId));
        _level.linkThing(tidx, _player.x, _player.y);
        _triggerVm.onCellEntered(_player.x, _player.y);
    }
    playSfx(aod::SFX_ITEM_PICKUP);
    _invInfoText = "Dropped: " + itemName(itemId);
    logMessage(_invInfoText);
}

bool Game::useItemById(uint16_t id) {
    if (id <= 0x07) { // Armor
        int16_t prev = _player.equippedArmor;
        _player.equippedArmor = static_cast<int16_t>(id);
        if (prev >= 0) _player.inventory.push_back(static_cast<uint16_t>(prev));
        _invInfoText = "Equipped: " + itemName(id);
        logMessage(_invInfoText);
        return true;
    } else if ((id >= 0x08 && id <= 0x1B) || id == 0xC2) { // Weapon
        int16_t prev = _player.equippedWeapon;
        _player.equippedWeapon = static_cast<int16_t>(id);
        if (prev >= 0) _player.inventory.push_back(static_cast<uint16_t>(prev));
        _invInfoText = "Equipped: " + itemName(id);
        logMessage(_invInfoText);
        return true;
    } else if (id >= 0x97 && id <= 0xA1) { // Amulets (passive stat/protection/regen bonuses)
        int16_t prev = _player.equippedAmulet;
        _player.equippedAmulet = static_cast<int16_t>(id);
        if (prev >= 0) _player.inventory.push_back(static_cast<uint16_t>(prev));
        _invInfoText = "Wore: " + itemName(id);
        logMessage(_invInfoText);
        return true;
    } else if (id >= 0x73 && id <= 0x78) { // Containers (Leather Sacks & Chests, ANVIL.EXE 0x24b3d)
        _openContainerId = (_openContainerId == static_cast<int16_t>(id)) ? -1 : static_cast<int16_t>(id);
        _invInfoText = (_openContainerId >= 0) ? ("Opened: " + itemName(id)) : "Closed container.";
        return false; // Keep container in inventory/cursor!
    } else if (id >= 0x44 && id <= 0x51) { // Illustrated Spell Scrolls (RES.000[0x023C..0x0249])
        uint8_t spId = RpgTables::SCROLL_TO_SPELL[id - 0x44];
        _scriptHost.learnSpell(spId);
        _invInfoText = "Read: " + itemName(id);
        openScrollReader(id, _mode);
        return false; // Keep scroll readable in bag
    } else if (id >= 0x52 && id <= 0x6A) { // Lore Scrolls, Books & Parchments (RES.000[0x017A + id])
        _invInfoText = "Read: " + itemName(id);
        openScrollReader(id, _mode);
        return false; // Never destroy lore/quest scrolls!
    } else if (id >= 0x8D && id <= 0x92) { // Spell Figurines & Cube of Magic Immersion
        static constexpr int FIG_SPELL[6] = {0, 16, 26, 18, -1, 27};
        int sp = FIG_SPELL[id - 0x8D];
        if (sp >= 0) {
            castSpellById(sp, _player.x, _player.y, _player.dir, false);
            _invInfoText = "Activated: " + itemName(id);
        } else {
            _player.poisoned = false;
            _invInfoText = "Dispelled afflictions.";
        }
        return false;
    } else if (id == 0xB1 || id == 0xC0) { // Rod/Staff of Unmaking -> Ritual of Unmaking
        castSpellById(25, _player.x, _player.y, _player.dir, false);
        _invInfoText = "Activated: " + itemName(id);
        return false;
    } else if (id == 0xC1) { // Rod of Magic Immersion -> dispels all magic effects / poison
        _player.poisoned = false;
        _invInfoText = "Dispelled all afflictions.";
        logMessage(_invInfoText);
        return false;
    } else if (id >= 0x1D && id <= 0x2B) { // Elemental Shrine offering gems used from hand (ANVIL.EXE 0x34752)
        int fx = (_player.x + DIR_DX[_player.dir]) & aod::MAP_MASK;
        int fy = (_player.y + DIR_DY[_player.dir]) & aod::MAP_MASK;
        uint16_t cur = _level.headAt(fx, fy);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            auto& t = _level.things[cur];
            if (t.type == Thing::TYPE_PROP && t.resId == makeResId(aod::RES_SPRITES, aod::PROP_SHRINE_ELEM) && !(t.param & 0x0100u)) {
                t.param |= 0x0100u;
                playSfx(aod::SFX_SHRINE);
                _invInfoText = "Placed " + itemName(id) + " on the shrine.";
                logMessage(_invInfoText);
                return true;
            }
            cur = t.next;
        }
        _invInfoText = "Face an Elemental Shrine to use " + itemName(id) + ".";
        return false;
    } else if (id == 0xD2) { // Special Level 5 (1,17) South quest trigger (ANVIL.EXE 0x358ce..0x35995)
        if (_player.levelId == 5 && _player.x == 1 && _player.y == 17 && _player.dir == 2) {
            if (_anvilDat.vars.size() > 0x7B) _anvilDat.vars[0x7B] = 1;
            playSfx(8);
            _invInfoText = "The relic resonates with ancient power!";
            logMessage(_invInfoText);
            return true;
        }
        _invInfoText = "Cannot use " + itemName(id) + " here.";
        return false;
    } else if (id == 0xD6) { // Whistle of Fiery Beckons (ANVIL.EXE 0x34897)
        playSfx(0x75);
        _invInfoText = "The Whistle of Fiery Beckons rings out!";
        logMessage(_invInfoText);
        return false;
    } else if (id == 0xA9) { // Ivory Void Half -> regenerates 50d10 SP (ANVIL.EXE 0x34962)
        int gain = rollDice("50d10");
        _player.sp = std::min(_player.maxSp, _player.sp + gain);
        _invInfoText = "Restored " + std::to_string(gain) + " SP!";
        logMessage(_invInfoText);
        return true;
    } else if (id == 0xAA) { // Jet Void Half -> regenerates all used SP (ANVIL.EXE 0x3491e)
        _player.sp = _player.maxSp;
        _invInfoText = "Spell points fully restored!";
        logMessage(_invInfoText);
        return true;
    } else if (id == 0xAC) { // Symbol of Flesh - Gold -> regenerates all lost HP (ANVIL.EXE 0x3492a)
        _player.hp = _player.maxHp;
        _player.poisoned = false;
        _invInfoText = "Health fully restored!";
        logMessage(_invInfoText);
        return true;
    } else if (id == 0xBC) { // Eye of Insight -> reveals entire floor automap (ANVIL.EXE 0x3487b)
        for (auto& fl : _level.mapFlags) fl |= 0x01;
        _invInfoText = "Eye of Insight reveals the entire map!";
        logMessage(_invInfoText);
        return false;
    } else if (id == 0xBE) { // Hourglass of Temporal Freeze -> freezes all monsters on floor (ANVIL.EXE 0x348d1)
        for (auto& m : _level.monsters) {
            if (m.active && !m.isNpc) m.frozenMs = 15000;
        }
        _invInfoText = "Time freezes around your foes!";
        logMessage(_invInfoText);
        return false;
    } else if (id == 0xB7 || id == 0xE8) { // Coffer (0xB7) + Dark Slag (0xE8) -> Coffer Containing the Dark Slag (0xBB)
        uint16_t other = (id == 0xB7) ? 0xE8 : 0xB7;
        if (_scriptHost.hasOrTakeItem(other, true)) {
            _player.inventory.push_back(0xBB);
            _invInfoText = "Placed Dark Slag into the Coffer!";
            logMessage(_invInfoText);
            return true;
        }
        _invInfoText = "Needs " + itemName(other) + ".";
        return false;
    } else if (id == 0xAE) { // Iron Titan Giant Shrink Puzzle (ANVIL.EXE 0x353f5..0x35530)
        if (_player.levelId >= 20 && _player.levelId <= 22 && _player.x == 14 && _player.y == 16 && _anvilDat.vars.size() > 0x59) {
            if (_player.levelId == 20) _anvilDat.vars[0x56] = 1;
            else if (_player.levelId == 21) { _anvilDat.vars[0x56] = 1; _anvilDat.vars[0x57] = 1; }
            else if (_player.levelId == 22) { _anvilDat.vars[0x56] = 1; _anvilDat.vars[0x57] = 1; _anvilDat.vars[0x58] = 1; }
            playSfx(aod::SFX_DOOR_SLIDE);
            _invInfoText = "The giant shrinks before your eyes!";
            logMessage(_invInfoText);
            return false;
        }
        _invInfoText = "Cannot use " + itemName(id) + " here.";
        return false;
    } else if (id == 0xD1) { // Enchanted Sea Conch (ANVIL.EXE 0x35870..0x358b6 -> Encounter 9)
        if ((_player.outsideNode == 7 && _player.outsideHeading == 0) ||
            (_player.outsideNode == 8 && _player.outsideHeading == 4)) {
            returnHeldItemToBag();
            if (_encounterVm.startEncounter(9)) {
                _mode = GameMode::Dialogue;
            }
            return false;
        }
        _invInfoText = "Face the open water to sound the conch.";
        return false;
    } else if (id == 0xD3) { // Horn of Summons (ANVIL.EXE 0x3599a..0x35a31 -> d10steed.dfa)
        if (_player.outsideNode == 0x46) {
            playSfx(0xD3);
            returnHeldItemToBag();
            _pendingOutsideNode = 0x47;
            _pendingOutsideHeading = 4;
            if (_vfs.exists("d10steed.dfa")) playCutscene({"d10steed.dfa"}, GameMode::Outside);
            else { _player.outsideNode = 0x47; _player.outsideHeading = 4; _mode = GameMode::Outside; }
            return false;
        }
        _invInfoText = "The horn echoes across the silent land.";
        return false;
    } else if (id == 0xE6) { // Trumpet of Earthen Quake (ANVIL.EXE 0x35a36..0x35b00 -> wtrwhl01.dfa)
        if (_player.outsideNode == 0x10) {
            playSfx(0x76);
            returnHeldItemToBag();
            if (_anvilDat.vars.size() > 0x18) {
                _anvilDat.vars[0x16] = 0x0E;
                _anvilDat.vars[0x18] = 0x10;
            }
            _pendingOutsideNode = 0x0E;
            _pendingOutsideHeading = 0;
            if (_vfs.exists("wtrwhl01.dfa")) playCutscene({"wtrwhl01.dfa"}, GameMode::Outside);
            else { _player.outsideNode = 0x0E; _player.outsideHeading = 0; _mode = GameMode::Outside; }
            return false;
        }
        _invInfoText = "The trumpet rumbles softly.";
        return false;
    } else if (id >= 0x7B && id <= 0x8C) { // Potions & Elixirs
        std::string nm = itemName(id);
        if (nm.find("Strength") != std::string::npos) {
            _player.strengthBuffMs = 60000;
            _invInfoText = "Drank " + nm + " (+4 Strength)";
        } else if (nm.find("Stamina") != std::string::npos) {
            _player.staminaBuffMs = 60000;
            _invInfoText = "Drank " + nm + " (+4 Stamina)";
        } else if (nm.find("Agility") != std::string::npos) {
            _player.agilityBuffMs = 60000;
            _invInfoText = "Drank " + nm + " (+4 Agility)";
        } else if (nm.find("Fire") != std::string::npos) {
            _player.fireHavenMs = 60000;
            _invInfoText = "Drank " + nm + " (Fire Resist)";
        } else {
            _player.hp = std::min(_player.maxHp, _player.hp + 35);
            _player.sp = std::min(_player.maxSp, _player.sp + 25);
            _player.poisoned = false;
            _invInfoText = "Drank " + nm + " (+35 HP, +25 SP)";
        }
        logMessage(_invInfoText);
        return true;
    } else {
        // Keys, quest items, rings, lanterns: NEVER destroy on Use!
        _invInfoText = "Cannot use " + itemName(id) + " here.";
        logMessage(_invInfoText);
        return false;
    }
}

void Game::useInventoryItem(size_t invIdx) {
    if (invIdx >= _player.inventory.size()) return;
    uint16_t id = _player.inventory[invIdx];
    _player.inventory.erase(_player.inventory.begin() + static_cast<ptrdiff_t>(invIdx));
    if (!useItemById(id)) {
        _player.inventory.insert(_player.inventory.begin() + static_cast<ptrdiff_t>(invIdx), id);
    }
}

void Game::travelOutside() {
    if (_player.outsideNode < 0 || static_cast<size_t>(_player.outsideNode) >= _anvilDat.outside.size()) return;
    const auto& node = _anvilDat.outside[_player.outsideNode];
    int cur = _player.outsideNode;
    int hdg = _player.outsideHeading & 15;
    int16_t dest = _anvilDat.resolveVal(node.headings[hdg].destNode);

    if (dest == 0 || dest == 0xFE) return;

    // Exact ANVIL.EXE 0x2e863 -> 0x2e334: Victory Ending Sequence!
    // Checks item 0xBB (Coffer Containing the Dark Slag) and item 0xDB (Hallowed Wreath of Elder Leaves)
    if (dest == 0x63) {
        bool hasCoffer = hasItemAnywhere(0xBB);
        bool hasWreath = hasItemAnywhere(0xDB);
        std::vector<std::string> endingDfas;
        if (_vfs.exists("864zz.dfa")) endingDfas.push_back("864zz.dfa");
        if (hasCoffer && hasWreath) {
            if (_vfs.exists("win1.dfa"))  endingDfas.push_back("win1.dfa");
            if (_vfs.exists("win3a.dfa")) endingDfas.push_back("win3a.dfa");
            if (_vfs.exists("win3b.dfa")) endingDfas.push_back("win3b.dfa");
        } else if (hasCoffer) {
            if (_vfs.exists("win1.dfa"))  endingDfas.push_back("win1.dfa");
            if (_vfs.exists("win2.dfa"))  endingDfas.push_back("win2.dfa");
        }
        if (!endingDfas.empty()) {
            playCutscene(endingDfas, GameMode::TitleMenu);
        } else {
            _mode = GameMode::TitleMenu;
        }
        return;
    }

    char dfaBuf[32];
    // Dungeon entry: %02d%1Xzz.DFA (0x2e630)
    if (dest == 0xFF || dest == 0x11) {
        std::snprintf(dfaBuf, sizeof(dfaBuf), "%02d%1Xzz.DFA", cur, hdg);
        _pendingDungeonLvl = node.enterLevel;
        _pendingDungeonX = node.enterX;
        _pendingDungeonY = node.enterY;
        _pendingDungeonDir = node.enterFacing;
        if (_vfs.exists(dfaBuf)) {
            playCutscene({dfaBuf}, GameMode::Dungeon);
        } else {
            _pendingDungeonLvl = -1;
            enterLevel(node.enterLevel, node.enterX, node.enterY, node.enterFacing);
        }
        return;
    }

    if (dest > 0 && static_cast<size_t>(dest) < _anvilDat.outside.size()) {
        // Default overworld travel DFA: %02d%1X%02d.DFA (with %02d%1X%02dx.DFA overrides from 0x2e8a3)
        bool useAltX = false;
        if ((cur == 53 && hdg == 0xC && _player.heroIndex == 2) ||
            (cur == 54 && hdg == 0x0 && _player.heroIndex == 2) ||
            (cur == 55 && hdg == 0x8 && _player.heroIndex == 2)) {
            useAltX = true;
        }
        std::snprintf(dfaBuf, sizeof(dfaBuf), useAltX ? "%02d%1X%02dx.DFA" : "%02d%1X%02d.DFA", cur, hdg, dest);
        _pendingOutsideNode = dest;
        _pendingOutsideHeading = -1;
        if (dest == 0x10) _pendingOutsideHeading = 1;
        else if (dest == 0x43) _pendingOutsideHeading = 8;
        else if (dest == 0x56) _pendingOutsideHeading = 0;

        if (_vfs.exists(dfaBuf)) {
            playCutscene({dfaBuf}, GameMode::Outside);
        } else {
            _player.outsideNode = dest;
            if (_pendingOutsideHeading >= 0) _player.outsideHeading = _pendingOutsideHeading;
            _pendingOutsideNode = -1;
            _pendingOutsideHeading = -1;
            // Exact ANVIL.EXE 0x2e4a0..0x2e5b5: Overworld node/heading auto-encounters & hero monologues
            int oKey = ((_player.outsideNode & 0xFF) << 4) | (_player.outsideHeading & 15);
            if (oKey == 0x28 && _anvilDat.vars.size() > 0x32 && _anvilDat.vars[0x32] == 0) {
                if (_encounterVm.startEncounter(6)) _mode = GameMode::Dialogue;
            } else if (oKey == 0x12D) {
                if (_encounterVm.startEncounter(20)) _mode = GameMode::Dialogue;
            } else if (oKey == 0x44) {
                _triggerVm.playHeroMonologue(12);
            } else if (oKey == 0x70) {
                _triggerVm.playHeroMonologue(11);
            } else if (oKey == 0xD0) {
                _triggerVm.playHeroMonologue(9);
            } else if (oKey == 0x101) {
                _triggerVm.playHeroMonologue(8);
            } else if (oKey == 0x348) {
                _triggerVm.playHeroMonologue(15);
            }
        }
    }
}

void Game::applyUiPalette() {
    if (const D3GR* pal = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_PALETTE_GAME))) {
        if (pal->palette().present) _video.setPaletteFromD3GR(*pal);
    }
}

const AnimScript& Game::getOrLoadAnimScript(uint16_t scriptIdx) {
    auto it = _animScripts.find(scriptIdx);
    if (it == _animScripts.end()) {
        AnimScript as;
        as.load(_res, scriptIdx);
        it = _animScripts.emplace(scriptIdx, std::move(as)).first;
    }
    return it->second;
}

bool Game::isChestProp(uint32_t resId) {
    return resFileNum(resId) == aod::RES_SPRITES &&
           resIndex(resId) >= aod::PROP_CHEST_FIRST &&
           resIndex(resId) <= aod::PROP_CHEST_LAST;
}

void Game::initLevelNpcs() {
    // Exact ANVIL.EXE 0x1dd5b..0x1dddd: initialize every NPC's AnimScript state 0 frame & initial overlay
    for (auto& m : _level.monsters) {
        if (!m.active || !m.isNpc || m.thingIdx >= DungeonLevel::MAX_THINGS) continue;
        auto& t = _level.things[m.thingIdx];
        uint16_t npcIdx = m.monsterType;
        const auto& as = getOrLoadAnimScript(static_cast<uint16_t>(aod::NPC_SCRIPT_BASE + npcIdx));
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

    int talkX = (_player.x + DIR_DX[_player.dir]) & aod::MAP_MASK;
    int talkY = (_player.y + DIR_DY[_player.dir]) & aod::MAP_MASK;

    for (auto& m : _level.monsters) {
        if (!m.active || !m.isNpc || m.thingIdx >= DungeonLevel::MAX_THINGS) continue;
        auto& t = _level.things[m.thingIdx];
        uint16_t npcIdx = m.monsterType;
        const auto* info = (npcIdx < 52) ? &RpgTables::NPC_ANIM_INFO[npcIdx] : nullptr;

        bool speaking = (_mode == GameMode::Dialogue && _dialogueSpeaking && !_dialogueCurrentIsPlayer &&
                         t.x == talkX && t.y == talkY);

        if (!speaking && info && t.resId != makeResId(3, 0x3A) && t.resId != makeResId(3, 0x5A)) {
            if (t.resId == makeResId(3, 0x41) || t.resId == makeResId(3, 0x43)) {
                // Exact ANVIL.EXE 0x1ffe8..0x20019: conditional overlay from vars[0x7A]
                m.overlayFrame = (_anvilDat.vars.size() > 0x7A && _anvilDat.vars[0x7A] > 0)
                                     ? static_cast<uint8_t>(_anvilDat.vars[0x7A])
                                     : 0;
            } else {
                m.overlayFrame = info->initOverlay;
            }
        }

        // Exact ANVIL.EXE 0x1c430..0x1c495: NPC 24 (RES.003[0x4A]) vars[0x4E] trigger state machine
        if (t.resId == makeResId(3, 0x4A) && _anvilDat.vars.size() > 0x4E) {
            if (t.frame > 7 && t.frame < 17) {
                if (t.frame >= 13) _anvilDat.vars[0x4E] = 1;
                continue;
            }
            if (t.frame == 17) {
                t.frame = 18;
                _anvilDat.vars[0x4E] = 2;
                uint16_t sIdx4A = static_cast<uint16_t>(52 + npcIdx);
                auto it4A = _animScripts.find(sIdx4A);
                if (it4A != _animScripts.end()) m.animPos = it4A->second.stateOffsets[3];
            }
        }

        // Exact ANVIL.EXE 0x1c495..0x1c5cd: advance NPC AnimScript bytecode
        const auto& as = getOrLoadAnimScript(static_cast<uint16_t>(aod::NPC_SCRIPT_BASE + npcIdx));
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
                _level.unlinkThing(m.thingIdx);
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
        uint16_t cur = _level.headAt(cx, cy);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            const auto& bt = _level.things[cur];
            if ((bt.type == Thing::TYPE_ARCH && bt.state == 0) ||
                (bt.type == Thing::TYPE_DOOR && bt.w1 == 0 && bt.w2 == 0 && bt.state == 0) ||
                (bt.type == Thing::TYPE_SECRET_W1 && !(bt.flags & 0x01))) {
                return true;
            }
            cur = bt.next;
        }
        return false;
    };

    for (auto& m : _level.monsters) {
        if (!m.active || m.isNpc || m.thingIdx >= DungeonLevel::MAX_THINGS) continue;
        auto& t = _level.things[m.thingIdx];
        if (t.state == 1) continue;

        const auto& monAnim = getOrLoadAnimScript(static_cast<uint16_t>(aod::MONSTER_SCRIPT_BASE + (m.monsterType % 98)));

        auto applyAnim = [&](int stIdx, int step, bool* outHit = nullptr) {
            bool flipH = false;
            int8_t sfxSlot = -2;
            uint8_t prevFrame = t.frame;
            t.frame = monAnim.sampleFrame(stIdx, step, &flipH, outHit, &sfxSlot);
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
                int deathLen = (monAnim.states.size() > 1 && !monAnim.states[1].empty())
                                   ? static_cast<int>(monAnim.states[1].size())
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

        int dx = _player.x - t.x;
        int dy = _player.y - t.y;
        int dist = std::abs(dx) + std::abs(dy);
        bool barrier = hasClosedBarrier(t.x, t.y) || hasClosedBarrier(_player.x, _player.y);

        // Dark Cloak of Shadow (spell 26): monsters do not pursue or shoot unless directly adjacent
        if (_player.shadowCloakMs > 0 && dist > 1) {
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
                if (_player.equippedAmulet == 0x9F) dmg = std::max(1, (dmg * 3) / 4);
                _player.hp -= dmg;
                _hurtFlashMs = 180;
                logMessage(_loc.fmt("log.monster_hit", {std::to_string(dmg)}));
                playSfx(static_cast<uint16_t>(3 + (m.monsterType % 46) * 6 + 2)); // monster attack
                // Venomous monsters can poison the player on hit
                if (!_player.poisoned && m.monsterType >= 10 && ms.atkDice >= 5 && (std::rand() % 100) < 15) {
                    _player.poisoned = true;
                    logMessage("You have been poisoned!");
                }
                if (_player.hp <= 0) {
                    if (_player.soulLinkMs > 0) {
                        _player.soulLinkMs = 0;
                        _player.hp = std::max(1, _player.maxHp / 3);
                        logMessage("Soul Link saves you from death!");
                        continue;
                    }
                    _player.hp = 0;
                    logMessage(_loc.tr("log.fallen"));
                    const char* failDfa = hasItemAnywhere(0xBB) ? "failendb.dfa" : "failenda.dfa";
                    if (_vfs.exists(failDfa)) playCutscene({failDfa}, GameMode::GameOver);
                    else _mode = GameMode::GameOver;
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
                    int lx = (t.x + DIR_DX[rDir] * step) & aod::MAP_MASK;
                    int ly = (t.y + DIR_DY[rDir] * step) & aod::MAP_MASK;
                    uint8_t c = _level.cell(lx, ly);
                    if (c == 0 || c == 1 || hasClosedBarrier(lx, ly)) { clearLos = false; break; }
                }
                if (clearLos && nowMs - m.lastAttackMs >= 2600 && (std::rand() % 100) < std::max<int>(msR.rangedChance, 15)) {
                    m.lastAttackMs = nowMs;
                    applyAnim(5, animTick); // State 5 = Ranged Attack
                    playSfxAt(static_cast<uint16_t>(3 + (m.monsterType % 46) * 6 + 3), t.x, t.y);
                    int spIdx = _level.allocThing();
                    if (spIdx >= 0) {
                        auto& pt = _level.things[spIdx];
                        pt.type = Thing::TYPE_PROP;
                        pt.resId = makeResId(3, static_cast<uint16_t>(0x00F4 + (msR.rangedSpell % 6)));
                        pt.flags = 0x03;
                        _level.linkThing(spIdx, t.x, t.y);
                        ActiveProjectile pr;
                        pr.thingIdx = spIdx;
                        pr.x = t.x; pr.y = t.y; pr.dir = rDir;
                        pr.power = std::max<int>(4, msR.atkDmg);
                        pr.school = 0;
                        pr.stepsLeft = dist + 1;
                        pr.isTrap = true;
                        pr.spellName = "Enemy Bolt";
                        _projectiles.push_back(std::move(pr));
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
                    int cx = (t.x + DIR_DX[rdir] * s) & aod::MAP_MASK;
                    int cy = (t.y + DIR_DY[rdir] * s) & aod::MAP_MASK;
                    uint8_t cc = _level.cell(cx, cy);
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
                if (std::abs(dx) >= std::abs(dy) && stepX != 0 && _level.isWalkable(t.x + stepX, t.y) &&
                    !(_level.flagsAt(t.x + stepX, t.y) & 0x80)) {
                    nx = (t.x + stepX) & aod::MAP_MASK;
                } else if (stepY != 0 && _level.isWalkable(t.x, t.y + stepY) &&
                           !(_level.flagsAt(t.x, t.y + stepY) & 0x80)) {
                    ny = (t.y + stepY) & aod::MAP_MASK;
                }
                if ((nx != t.x || ny != t.y) && !(nx == _player.x && ny == _player.y)) {
                    int ox = t.x, oy = t.y;
                    _level.moveThing(m.thingIdx, nx, ny);
                    _triggerVm.onCellLeft(ox, oy);
                    _triggerVm.onCellEntered(nx, ny);
                }
            }
        }
    }
}

bool Game::saveGame(int slot) {
    sysDirEnsure("saves");
    char path[64];
    std::snprintf(path, sizeof(path), "saves/save%02d.bin", slot);
    SysFile* f = sysFileOpen(path, SysFileMode::Write);
    if (!f) return false;
    uint32_t magic = aod::SAVE_MAGIC_V2;
    writePod(f, magic);
    writePod(f, _player.heroIndex);
    writePod(f, _player.levelId);
    writePod(f, _player.x);
    writePod(f, _player.y);
    writePod(f, _player.dir);
    writePod(f, _player.hp);
    writePod(f, _player.maxHp);
    writePod(f, _player.sp);
    writePod(f, _player.maxSp);
    writePod(f, _player.strength);
    writePod(f, _player.stamina);
    writePod(f, _player.agility);
    writePod(f, _player.power);
    writePod(f, _player.weaponXp);
    writePod(f, _player.magicXp);
    writePod(f, _player.weaponLevel);
    writePod(f, _player.magicLevel);
    writePod(f, _player.skillPoints);
    writePod(f, _player.equippedWeapon);
    writePod(f, _player.equippedArmor);
    writePod(f, _player.selectedSpellBookIdx);
    sysFileWrite(f, _player.weaponSkills.data(), 4 * sizeof(uint8_t));
    sysFileWrite(f, _player.magicSchools.data(), 7 * sizeof(uint8_t));
    uint8_t spells[24] = {};
    for (int i = 0; i < 24; ++i) spells[i] = _player.knownSpells[i] ? 1 : 0;
    sysFileWrite(f, spells, sizeof(spells));
    uint32_t invCnt = static_cast<uint32_t>(_player.inventory.size());
    writePod(f, invCnt);
    if (invCnt > 0) sysFileWrite(f, _player.inventory.data(), invCnt * sizeof(uint16_t));
    uint32_t jCnt = static_cast<uint32_t>(_player.journal.size());
    writePod(f, jCnt);
    if (jCnt > 0) sysFileWrite(f, _player.journal.data(), jCnt * sizeof(int));
    uint32_t varCnt = static_cast<uint32_t>(_anvilDat.vars.size());
    writePod(f, varCnt);
    if (varCnt > 0) sysFileWrite(f, _anvilDat.vars.data(), varCnt * sizeof(int16_t));
    sysFileWrite(f, _level.mapFlags.data(), _level.mapFlags.size());
    writePod(f, _player.outsideNode);
    writePod(f, _player.outsideHeading);
    uint8_t pois = _player.poisoned ? 1 : 0;
    writePod(f, pois);
    uint32_t encCnt = static_cast<uint32_t>(_anvilDat.encounters.size());
    writePod(f, encCnt);
    for (const auto& e : _anvilDat.encounters) {
        for (int t = 0; t < 16; ++t) {
            writePod(f, e.topics[t].flags);
            writePod(f, e.topics[t].topicId);
        }
        writePod(f, e.visitCount);
    }
    writePod(f, _player.equippedAmulet);
    uint32_t contCnt = static_cast<uint32_t>(_player.containerContents.size());
    writePod(f, contCnt);
    for (const auto& kv : _player.containerContents) {
        uint16_t cid = kv.first;
        uint32_t sz = static_cast<uint32_t>(kv.second.size());
        writePod(f, cid);
        writePod(f, sz);
        if (sz > 0) sysFileWrite(f, kv.second.data(), sz * sizeof(uint16_t));
    }
    if (_level.levelId >= 0) _levelCache[_level.levelId] = _level;
    uint32_t lvlTag = aod::SAVE_TAG_LEVELS;
    uint32_t lvlCnt = static_cast<uint32_t>(_levelCache.size());
    writePod(f, lvlTag);
    writePod(f, lvlCnt);
    for (const auto& kv : _levelCache) {
        const auto& lv = kv.second;
        writePod(f, lv.levelId);
        sysFileWrite(f, lv.mapFlags.data(), lv.mapFlags.size());
        sysFileWrite(f, lv.cellThingHead.data(), lv.cellThingHead.size() * sizeof(uint16_t));
        uint32_t tCnt = static_cast<uint32_t>(lv.things.size());
        writePod(f, tCnt);
        sysFileWrite(f, lv.things.data(), tCnt * sizeof(Thing));
        uint32_t mCnt = static_cast<uint32_t>(lv.monsters.size());
        writePod(f, mCnt);
        for (const auto& m : lv.monsters) {
            uint8_t act = m.active ? 1 : 0;
            writePod(f, act);
            writePod(f, m.hp);
            writePod(f, m.animState);
            uint32_t lsz = static_cast<uint32_t>(m.lootItems.size());
            writePod(f, lsz);
            if (lsz > 0) sysFileWrite(f, m.lootItems.data(), lsz * sizeof(uint16_t));
        }
    }
    uint32_t noteTag = aod::SAVE_TAG_NOTES;
    uint32_t noteCnt = static_cast<uint32_t>(_player.mapNotes.size());
    writePod(f, noteTag);
    writePod(f, noteCnt);
    for (const auto& kv : _player.mapNotes) {
        uint32_t key = kv.first;
        uint16_t len = static_cast<uint16_t>(std::min<size_t>(kv.second.size(), 64));
        writePod(f, key);
        writePod(f, len);
        if (len > 0) sysFileWrite(f, kv.second.data(), len);
    }
    sysFileClose(f);
    logMessage(_loc.fmt("log.saved", {std::to_string(slot)}));
    return true;
}

bool Game::loadGame(int slot) {
    char path[64];
    std::snprintf(path, sizeof(path), "saves/save%02d.bin", slot);
    SysFile* f = sysFileOpen(path, SysFileMode::Read);
    if (!f) {
        logMessage(_loc.fmt("log.no_save", {std::to_string(slot)}));
        return false;
    }
    _levelCache.clear();
    _level.levelId = -1;
    uint32_t magic = 0;
    if (!readPod(f, magic) || (magic != aod::SAVE_MAGIC_V2 && magic != aod::SAVE_MAGIC_V1)) {
        sysFileClose(f);
        return false;
    }
    int lid = 0, px = 0, py = 0, pdir = 0;
    readPod(f, _player.heroIndex);
    readPod(f, lid);
    readPod(f, px);
    readPod(f, py);
    readPod(f, pdir);
    readPod(f, _player.hp);
    readPod(f, _player.maxHp);
    readPod(f, _player.sp);
    readPod(f, _player.maxSp);
    if (magic == aod::SAVE_MAGIC_V2) {
        readPod(f, _player.strength);
        readPod(f, _player.stamina);
        readPod(f, _player.agility);
        readPod(f, _player.power);
    }
    readPod(f, _player.weaponXp);
    readPod(f, _player.magicXp);
    if (magic == aod::SAVE_MAGIC_V2) {
        readPod(f, _player.weaponLevel);
        readPod(f, _player.magicLevel);
        readPod(f, _player.skillPoints);
        readPod(f, _player.equippedWeapon);
        readPod(f, _player.equippedArmor);
        readPod(f, _player.selectedSpellBookIdx);
        sysFileRead(f, _player.weaponSkills.data(), 4 * sizeof(uint8_t));
        sysFileRead(f, _player.magicSchools.data(), 7 * sizeof(uint8_t));
        uint8_t spells[24] = {};
        sysFileRead(f, spells, sizeof(spells));
        for (int i = 0; i < 24; ++i) _player.knownSpells[i] = (spells[i] != 0);
    }
    readCappedVec(f, _player.inventory, 1024);
    std::vector<uint8_t> savedFlags;
    if (magic == aod::SAVE_MAGIC_V2) {
        readCappedVec(f, _player.journal, 1024);
        uint32_t varCnt = 0;
        if (readPod(f, varCnt)) {
            uint32_t varRead = std::min<uint32_t>(varCnt, static_cast<uint32_t>(_anvilDat.vars.size()));
            if (varRead > 0) sysFileRead(f, _anvilDat.vars.data(), varRead * sizeof(int16_t));
            if (varCnt > varRead) {
                sysFileSeek(f, static_cast<int64_t>((varCnt - varRead) * sizeof(int16_t)), SysSeekOrigin::Cur);
            }
        }
        savedFlags.resize(4096);
        if (sysFileRead(f, savedFlags.data(), 4096) != 4096) savedFlags.clear();
        int oNode = 0, oHdg = 0;
        uint8_t pois = 0;
        uint32_t encCnt = 0;
        if (readPod(f, oNode) && readPod(f, oHdg) && readPod(f, pois) && readPod(f, encCnt)) {
            _player.outsideNode = oNode;
            _player.outsideHeading = oHdg;
            _player.poisoned = (pois != 0);
            for (uint32_t i = 0; i < encCnt && i < _anvilDat.encounters.size(); ++i) {
                auto& e = _anvilDat.encounters[i];
                for (int t = 0; t < 16; ++t) {
                    readPod(f, e.topics[t].flags);
                    readPod(f, e.topics[t].topicId);
                }
                readPod(f, e.visitCount);
            }
            int16_t eqAm = -1;
            uint32_t contCnt = 0;
            _player.containerContents.clear();
            if (readPod(f, eqAm) && readPod(f, contCnt)) {
                _player.equippedAmulet = eqAm;
                for (uint32_t c = 0; c < contCnt && c < 16; ++c) {
                    uint16_t cid = 0;
                    if (readPod(f, cid)) {
                        readCappedVec(f, _player.containerContents[cid], 32);
                    }
                }
                uint32_t lvlTag = 0, lvlCnt = 0;
                if (readPod(f, lvlTag) && lvlTag == aod::SAVE_TAG_LEVELS && readPod(f, lvlCnt)) {
                    for (uint32_t li = 0; li < lvlCnt && li < 32; ++li) {
                        int clid = -1;
                        if (!readPod(f, clid)) break;
                        DungeonLevel lv;
                        if (!lv.load(_vfs, clid)) break;
                        sysFileRead(f, lv.mapFlags.data(), lv.mapFlags.size());
                        sysFileRead(f, lv.cellThingHead.data(), lv.cellThingHead.size() * sizeof(uint16_t));
                        uint32_t tCnt = 0;
                        if (readPod(f, tCnt) && tCnt <= lv.things.size()) {
                            sysFileRead(f, lv.things.data(), tCnt * sizeof(Thing));
                        }
                        uint32_t mCnt = 0;
                        if (readPod(f, mCnt)) {
                            for (uint32_t mi = 0; mi < mCnt; ++mi) {
                                uint8_t act = 0, aSt = 3;
                                int mhp = 0;
                                readPod(f, act);
                                readPod(f, mhp);
                                readPod(f, aSt);
                                std::vector<uint16_t> loot;
                                readCappedVec(f, loot, 32);
                                if (mi < lv.monsters.size()) {
                                    lv.monsters[mi].active = (act != 0);
                                    lv.monsters[mi].hp = mhp;
                                    lv.monsters[mi].animState = aSt;
                                    lv.monsters[mi].lootItems = std::move(loot);
                                }
                            }
                        }
                        _levelCache[clid] = std::move(lv);
                    }
                    uint32_t noteTag = 0, noteCnt = 0;
                    _player.mapNotes.clear();
                    if (readPod(f, noteTag) && noteTag == aod::SAVE_TAG_NOTES && readPod(f, noteCnt)) {
                        for (uint32_t ni = 0; ni < noteCnt && ni < 256; ++ni) {
                            uint32_t key = 0;
                            uint16_t len = 0;
                            if (readPod(f, key) && readPod(f, len)) {
                                uint16_t toRead = std::min<uint16_t>(len, 64);
                                std::string s(toRead, '\0');
                                if (toRead > 0) sysFileRead(f, &s[0], toRead);
                                if (len > toRead) sysFileSeek(f, static_cast<int64_t>(len - toRead), SysSeekOrigin::Cur);
                                _player.mapNotes[key] = std::move(s);
                            }
                        }
                    }
                }
            }
        }
    }
    sysFileClose(f);
    _player.name = _res.getString(static_cast<uint16_t>(733 + std::clamp(_player.heroIndex, 0, 4)));
    if (_player.name.empty()) _player.name = HERO_NAMES[std::clamp(_player.heroIndex, 0, 4)];
    enterLevel(lid, px, py, pdir);
    bool needsNpcInit = false;
    for (const auto& m : _level.monsters) {
        if (m.active && m.isNpc && m.overlayResId == 0) { needsNpcInit = true; break; }
    }
    if (needsNpcInit) initLevelNpcs();
    if (savedFlags.size() == _level.mapFlags.size()) {
        std::memcpy(_level.mapFlags.data(), savedFlags.data(), savedFlags.size());
    }
    logMessage(_loc.fmt("log.loaded", {std::to_string(slot)}));
    return true;
}

void Game::loadOptions() {
    // Exact ANVIL.EXE 7-byte OPTIONS.DAT layout (0x812ec..0x812f2): uint32 flags, uint8 vol, int8 bal, int8 bright
    uint8_t buf[7] = {};
    bool loaded = false;
    if (SysFile* f = sysFileOpen("saves/options.dat", SysFileMode::Read)) {
        loaded = (sysFileRead(f, buf, sizeof(buf)) == sizeof(buf));
        sysFileClose(f);
    } else if (SysFile* f2 = sysFileOpen((_vfs.dataDir() + "/DATA/OPTIONS.DAT").c_str(), SysFileMode::Read)) {
        loaded = (sysFileRead(f2, buf, sizeof(buf)) == sizeof(buf));
        sysFileClose(f2);
    }
    if (loaded) {
        uint32_t fl = static_cast<uint32_t>(buf[0]) | (static_cast<uint32_t>(buf[1]) << 8) |
                      (static_cast<uint32_t>(buf[2]) << 16) | (static_cast<uint32_t>(buf[3]) << 24);
        _optFlags = fl;
        _optVolume = std::clamp<int>(buf[4], 0, 80);
        _optBalance = std::clamp<int>(static_cast<int8_t>(buf[5]), -40, 40);
        _optBrightness = std::clamp<int>(static_cast<int8_t>(buf[6]), -40, 40);
        _video.setBrightness(static_cast<int8_t>(_optBrightness));
        applyOptionsAudio();
    }
}

void Game::saveOptions() {
    sysDirEnsure("saves");
    if (SysFile* f = sysFileOpen("saves/options.dat", SysFileMode::Write)) {
        uint8_t buf[7];
        buf[0] = static_cast<uint8_t>(_optFlags & 0xFFu);
        buf[1] = static_cast<uint8_t>((_optFlags >> 8) & 0xFFu);
        buf[2] = static_cast<uint8_t>((_optFlags >> 16) & 0xFFu);
        buf[3] = static_cast<uint8_t>((_optFlags >> 24) & 0xFFu);
        buf[4] = static_cast<uint8_t>(std::clamp(_optVolume, 0, 80));
        buf[5] = static_cast<uint8_t>(static_cast<int8_t>(std::clamp(_optBalance, -40, 40)));
        buf[6] = static_cast<uint8_t>(static_cast<int8_t>(std::clamp(_optBrightness, -40, 40)));
        sysFileWrite(f, buf, sizeof(buf));
        sysFileClose(f);
    }
}

bool Game::exportAutomapToFile() {
    // Exact ANVIL.EXE obj2.bin @ 0x61b05: export explored automap & notes to automaps/auto%02d.txt
    sysDirEnsure("automaps");
    char path[64];
    std::snprintf(path, sizeof(path), "automaps/auto%02d.txt", _level.levelId);
    SysFile* f = sysFileOpen(path, SysFileMode::Write);
    if (!f) {
        logMessage("Unable to create automap save file.");
        return false;
    }
    std::string out;
    out.reserve(64 * 66 + 512);
    out += "Anvil of Dawn - Automap Level " + std::to_string(_level.levelId) + "\n\n";
    for (int y = 0; y < DungeonLevel::MAP_SIZE; ++y) {
        for (int x = 0; x < DungeonLevel::MAP_SIZE; ++x) {
            if ((_level.flagsAt(x, y) & 0x01u) == 0) {
                out.push_back(' ');
                continue;
            }
            if (x == _player.x && y == _player.y) {
                out.push_back('@');
                continue;
            }
            uint8_t c = _level.cell(x, y);
            char ch = (c == 0xFF || c == 0x02) ? '.' : '#';
            uint16_t cur = _level.headAt(x, y);
            while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
                const auto& t = _level.things[cur];
                if (t.type == Thing::TYPE_STAIRS) ch = 'S';
                else if (t.type == Thing::TYPE_DOOR || t.type == Thing::TYPE_ARCH) ch = 'D';
                else if (t.type == Thing::TYPE_NPC) ch = 'N';
                else if (t.type == Thing::TYPE_MONSTER && t.state == 0) ch = 'M';
                cur = t.next;
            }
            out.push_back(ch);
        }
        out.push_back('\n');
    }
    bool wroteNoteHdr = false;
    for (const auto& kv : _player.mapNotes) {
        int nlvl = static_cast<int>((kv.first >> 12) & 0x3F);
        if (nlvl != _level.levelId) continue;
        if (!wroteNoteHdr) { out += "\nNotes:\n"; wroteNoteHdr = true; }
        int nx = static_cast<int>((kv.first >> 6) & aod::MAP_MASK);
        int ny = static_cast<int>(kv.first & aod::MAP_MASK);
        out += "  (" + std::to_string(nx) + "," + std::to_string(ny) + "): " + kv.second + "\n";
    }
    sysFileWrite(f, out.data(), out.size());
    sysFileClose(f);
    logMessage("Automap saved to file.");
    return true;
}

void Game::handleEvents() {
    SysEvent ev;
    while (sysPollEvent(ev)) {
        if (ev.type == SysEventType::Quit) {
            _running = false;
            return;
        }
        if (ev.type == SysEventType::MouseUp) {
            if (_optDragSlider != 0) saveOptions();
            _optDragSlider = 0;
            _automapDragging = false;
        }
        if (ev.type == SysEventType::MouseMove) {
            _mouseX = ev.mouseX;
            _mouseY = ev.mouseY;
            if (_mode == GameMode::HeroSelect) {
                _heroHover = heroAtX(_mouseX);
            } else if (_mode == GameMode::TitleMenu) {
                if (_mouseX >= 247 && _mouseY < 100) _titleSelection = 0;
                else if (_mouseX < 72 && _mouseY < 100) _titleSelection = 1;
                else if (_mouseX < 72 && _mouseY >= 100) _titleSelection = 2;
                else if (_mouseX >= 247 && _mouseY >= 100) _titleSelection = 3;
            } else if (_mode == GameMode::Automap && _automapDragging) {
                _automapPanX = std::clamp(_automapDragOrigPanX - (_mouseX - _automapDragStartX) / 8, -32, 32);
                _automapPanY = std::clamp(_automapDragOrigPanY - (_mouseY - _automapDragStartY) / 8, -32, 32);
            } else if (_mode == GameMode::Options && _optDragSlider != 0) {
                if (_optDragSlider == 1) {
                    _optVolume = std::clamp(80 - (_mouseY - 53), 0, 80);
                    applyOptionsAudio();
                } else if (_optDragSlider == 2) {
                    _optBalance = std::clamp(40 - (_mouseY - 53), -40, 40);
                    applyOptionsAudio();
                } else if (_optDragSlider == 3) {
                    _optBrightness = std::clamp(40 - (_mouseY - 67), -40, 40);
                    _video.setBrightness(static_cast<int8_t>(_optBrightness));
                }
            }
        }
        if (ev.type == SysEventType::TextInput) {
            if (_mode == GameMode::HeroSelect && _heroCustomizeMode && ev.textChar >= 32 && ev.textChar <= 126) {
                if (_heroCustomName.size() < 16) _heroCustomName.push_back(ev.textChar);
            } else if (_mode == GameMode::Automap && _automapEditingNote && ev.textChar >= 32 && ev.textChar <= 126) {
                if (_automapNoteDraft.size() < 36) _automapNoteDraft.push_back(ev.textChar);
            }
            continue;
        }
        if (ev.type == SysEventType::KeyDown) {
            SysKey k = ev.key;
            if (k == SysKey::F11 || (k == SysKey::Return && ev.modAlt)) {
                _video.toggleFullscreen();
                continue;
            }
            if (k == SysKey::N && ev.modCtrl) {
                _audio.setMuted(!_audio.isMuted());
                continue;
            }

            if (_mode == GameMode::Intro) {
                if (k == SysKey::Escape) {
                    _audio.stopAllPcm();
                    _cutsceneIdx = _cutsceneQueue.size();
                    advanceCutscene();
                } else if (k == SysKey::Space || k == SysKey::Return) {
                    _audio.stopAllPcm();
                    advanceCutscene();
                }
                continue;
            }

            if (_mode == GameMode::TitleMenu) {
                if (k == SysKey::Up || k == SysKey::W) _titleSelection = (_titleSelection + 3) % 4;
                else if (k == SysKey::Down || k == SysKey::S) _titleSelection = (_titleSelection + 1) % 4;
                else if (k == SysKey::Return || k == SysKey::Space) {
                    playSfx(aod::SFX_UI_CLICK);
                    if (_titleSelection == 0) _mode = GameMode::HeroSelect;
                    else if (_titleSelection == 1) { if (!loadGame(0)) _mode = GameMode::HeroSelect; }
                    else if (_titleSelection == 2) startIntroSequence();
                    else _running = false;
                } else if (k == SysKey::Escape) _running = false;
                continue;
            }

            if (_mode == GameMode::HeroSelect) {
                if (_heroCustomizeMode && k == SysKey::Backspace) {
                    if (!_heroCustomName.empty()) _heroCustomName.pop_back();
                } else if (k == SysKey::Left || k == SysKey::A) {
                    if (!_heroCustomizeMode) {
                        _heroHover = (_heroHover + 4) % 5;
                        _heroSelected = _heroHover;
                        _heroDetailOpen = false;
                    }
                } else if (k == SysKey::Right || k == SysKey::D) {
                    if (!_heroCustomizeMode) {
                        _heroHover = (_heroHover + 1) % 5;
                        _heroSelected = _heroHover;
                        _heroDetailOpen = false;
                    }
                } else if (k == SysKey::Return || (k == SysKey::Space && !_heroCustomizeMode)) {
                    playSfx(aod::SFX_UI_CLICK);
                    startNewGame(_heroSelected >= 0 ? _heroSelected : _heroHover);
                } else if (k == SysKey::Escape) {
                    if (_heroCustomizeMode) { _heroCustomizeMode = false; _heroCustomName.clear(); }
                    else if (_heroDetailOpen) _heroDetailOpen = false;
                    else _mode = GameMode::TitleMenu;
                }
                continue;
            }

            if (_mode == GameMode::Options) {
                if (k == SysKey::Escape) {
                    _mode = GameMode::Dungeon;
                    _renderer.onLevelLoaded(_level);
                }
                continue;
            }
            if (_mode == GameMode::SaveLoad) {
                if (k == SysKey::Escape) {
                    _mode = _saveLoadFromTitle ? GameMode::TitleMenu : GameMode::Dungeon;
                    if (_mode == GameMode::Dungeon) _renderer.onLevelLoaded(_level);
                } else if (k == SysKey::Up || k == SysKey::W) {
                    if (_saveSelected > 0) _saveSelected--;
                    if (_saveSelected < _saveScroll) _saveScroll = _saveSelected;
                } else if (k == SysKey::Down || k == SysKey::S) {
                    if (_saveSelected < 9) _saveSelected++;
                    if (_saveSelected >= _saveScroll + 5) _saveScroll = _saveSelected - 4;
                } else if (k == SysKey::Return) {
                    playSfx(aod::SFX_UI_CLICK);
                    if (_saveLoadFromTitle) {
                        if (loadGame(_saveSelected)) _saveLoadFromTitle = false;
                    } else {
                        saveGame(_saveSelected);
                    }
                }
                continue;
            }
            if (_mode == GameMode::Automap) {
                uint32_t cellKey = (static_cast<uint32_t>(_player.levelId & 0x3F) << 12) |
                                   (static_cast<uint32_t>(_player.y & aod::MAP_MASK) << 6) |
                                   static_cast<uint32_t>(_player.x & aod::MAP_MASK);
                if (_automapEditingNote) {
                    if (k == SysKey::Escape) {
                        _automapEditingNote = false;
                        _automapNoteDraft.clear();
                    } else if (k == SysKey::Return) {
                        if (_automapNoteDraft.empty()) _player.mapNotes.erase(cellKey);
                        else _player.mapNotes[cellKey] = _automapNoteDraft;
                        _automapEditingNote = false;
                        _automapNoteDraft.clear();
                        playSfx(aod::SFX_UI_CLICK);
                    } else if (k == SysKey::Backspace && !_automapNoteDraft.empty()) {
                        _automapNoteDraft.pop_back();
                    }
                    continue;
                }
                if (k == SysKey::M || k == SysKey::Tab || k == SysKey::Escape) {
                    _automapPanX = _automapPanY = 0;
                    _automapDragging = false;
                    _mode = GameMode::Dungeon;
                    _renderer.onLevelLoaded(_level);
                } else if (k == SysKey::N) {
                    _automapEditingNote = true;
                    auto it = _player.mapNotes.find(cellKey);
                    _automapNoteDraft = (it != _player.mapNotes.end()) ? it->second : "";
                } else if (k == SysKey::P) {
                    playSfx(aod::SFX_UI_CLICK);
                    exportAutomapToFile();
                } else if (k == SysKey::Left || k == SysKey::A) {
                    _automapPanX = std::max(-32, _automapPanX - 2);
                } else if (k == SysKey::Right || k == SysKey::D) {
                    _automapPanX = std::min(32, _automapPanX + 2);
                } else if (k == SysKey::Up || k == SysKey::W) {
                    _automapPanY = std::max(-32, _automapPanY - 2);
                } else if (k == SysKey::Down || k == SysKey::S) {
                    _automapPanY = std::min(32, _automapPanY + 2);
                } else if (k == SysKey::Space) {
                    _automapPanX = _automapPanY = 0;
                }
                continue;
            }
            if (_mode == GameMode::Journal) {
                if (k == SysKey::J || k == SysKey::Escape) {
                    _mode = GameMode::Dungeon;
                    _renderer.onLevelLoaded(_level);
                } else if (k == SysKey::Left || k == SysKey::A) {
                    if (_journalPage > 0) { _journalPage--; playSfx(306); }
                } else if (k == SysKey::Right || k == SysKey::D) {
                    if (_journalPage + 1 < static_cast<int>(_player.journal.size())) { _journalPage++; playSfx(306); }
                }
                continue;
            }
            if (_mode == GameMode::Spellbook) {
                if (k == SysKey::Escape || k == SysKey::B) {
                    _mode = GameMode::Dungeon;
                    _renderer.onLevelLoaded(_level);
                } else if (k == SysKey::Left || k == SysKey::A) {
                    cycleSpellbook(-1);
                    playSfx(306);
                } else if (k == SysKey::Right || k == SysKey::D) {
                    cycleSpellbook(1);
                    playSfx(306);
                }
                continue;
            }
            if (_mode == GameMode::ScrollReader) {
                if (k == SysKey::Escape || k == SysKey::Return || k == SysKey::Space) {
                    playSfx(aod::SFX_UI_CLICK);
                    _mode = _scrollReaderReturnMode;
                    if (_mode == GameMode::Dungeon) _renderer.onLevelLoaded(_level);
                }
                continue;
            }
            if (_mode == GameMode::Inventory) {
                if (k == SysKey::I || k == SysKey::Escape) {
                    returnHeldItemToBag();
                    _mode = GameMode::Dungeon;
                    _renderer.onLevelLoaded(_level);
                } else if (k == SysKey::B) {
                    returnHeldItemToBag();
                    _mode = GameMode::Spellbook;
                } else if (k == SysKey::U && !_player.inventory.empty()) {
                    useInventoryItem(_player.inventory.size() - 1);
                }
                continue;
            }
            if (_mode == GameMode::LevelUp) {
                if (k == SysKey::Up || k == SysKey::W) _levelUpCursor = (_levelUpCursor + 10) % 11;
                else if (k == SysKey::Down || k == SysKey::S) _levelUpCursor = (_levelUpCursor + 1) % 11;
                else if ((k == SysKey::Return || k == SysKey::Space) && _player.skillPoints > 0) {
                    if (_levelUpCursor < 4 && _player.weaponSkills[_levelUpCursor] < 10) {
                        _player.weaponSkills[_levelUpCursor]++;
                        _player.skillPoints--;
                    } else if (_levelUpCursor >= 4 && _player.magicSchools[_levelUpCursor - 4] < 10) {
                        _player.magicSchools[_levelUpCursor - 4]++;
                        _player.skillPoints--;
                    }
                } else if (k == SysKey::L || k == SysKey::Escape) {
                    _mode = GameMode::Dungeon;
                    _renderer.onLevelLoaded(_level);
                }
                continue;
            }
            if (_mode == GameMode::Dialogue) {
                if (k == SysKey::Escape) {
                    _audio.stopSpeech();
                    _dialogueQueue.clear();
                    _dialogueSpeaking = false;
                    _dialoguePendingExit = false;
                    _encounterVm.endEncounter();
                } else if (k == SysKey::Space || k == SysKey::Return) {
                    if (_dialogueSpeaking) {
                        _audio.stopSpeech();
                        advanceDialogueQueue();
                    }
                } else if (k >= SysKey::Num1 && k <= SysKey::Num9 && !_dialogueSpeaking) {
                    int row = static_cast<int>(k) - static_cast<int>(SysKey::Num1);
                    auto vis = _encounterVm.visibleTopics();
                    if (row >= 0 && static_cast<size_t>(row) < vis.size()) {
                        _dialogueSlidingTopic = vis[row].label;
                        _dialogueSlideY = 37 + row * 10;
                        _dialogueSlideAccumMs = 0;
                        _encounterVm.selectTopic(row);
                    }
                }
                continue;
            }
            if (_mode == GameMode::Outside) {
                if (k == SysKey::O || k == SysKey::Escape) {
                    _mode = GameMode::Dungeon;
                    _renderer.onLevelLoaded(_level);
                } else if (k == SysKey::Left || k == SysKey::A) {
                    _player.outsideHeading = (_player.outsideHeading + 15) & 15;
                } else if (k == SysKey::Right || k == SysKey::D) {
                    _player.outsideHeading = (_player.outsideHeading + 1) & 15;
                } else if (k == SysKey::Up || k == SysKey::W || k == SysKey::Return) {
                    travelOutside();
                }
                continue;
            }
            if (_mode == GameMode::GameOver) {
                if (k == SysKey::Return || k == SysKey::Space || k == SysKey::Escape) _mode = GameMode::TitleMenu;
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
                    if (_player.knownSpells[b]) {
                        _player.selectedSpellBookIdx = b;
                        int cost = std::max(5, RpgTables::SPELL_SP_COST[RpgTables::BOOK_TO_SPELL[b]] / 8);
                        logMessage(_loc.fmt("log.spell_sel", {spellName(b), std::to_string(cost)}));
                    }
                    break;
                }
                case SysKey::M: case SysKey::Tab:   _mode = GameMode::Automap; break;
                case SysKey::I:                     _mode = GameMode::Inventory; break;
                case SysKey::J:                     _mode = GameMode::Journal; break;
                case SysKey::B:                     _mode = GameMode::Spellbook; break;
                case SysKey::L:                     _mode = GameMode::LevelUp; break;
                case SysKey::O:                     if (!_anvilDat.outside.empty()) _mode = GameMode::Outside; break;
                case SysKey::LeftBracket:           enterLevel((_player.levelId + 31) % 32); break;
                case SysKey::RightBracket:          enterLevel((_player.levelId + 1) % 32); break;
                case SysKey::F5:                    saveGame(0); break;
                case SysKey::F9:                    loadGame(0); break;
                case SysKey::Escape:                _mode = GameMode::Options; break;
                default: break;
            }
        }

        if (ev.type == SysEventType::MouseDown) {
            _mouseX = ev.mouseX;
            _mouseY = ev.mouseY;
            if (_mode == GameMode::Intro) {
                _audio.stopAllPcm();
                advanceCutscene();
            } else if (_mode == GameMode::TitleMenu) {
                playSfx(aod::SFX_UI_CLICK);
                if (_mouseX >= 247 && _mouseY < 100) _mode = GameMode::HeroSelect;
                else if (_mouseX < 72 && _mouseY < 100) { _saveLoadFromTitle = true; _mode = GameMode::SaveLoad; }
                else if (_mouseX < 72 && _mouseY >= 100) startIntroSequence();
                else if (_mouseX >= 247 && _mouseY >= 100) _running = false;
            } else if (_mode == GameMode::HeroSelect) {
                if (_heroCustomizeMode) {
                    // Exact ANVIL.EXE 0x2a088..0x2a219 Customize Stats mode:
                    // Left-click stat row (y = 20..79, step 15) adds +1 (if bonus > 0 && stat < 10);
                    // Right-click subtracts -1 (if stat > baseStat).
                    if (_mouseY >= 18 && _mouseY < 80 && _mouseX >= 25 && _mouseX < 295) {
                        int row = std::clamp((_mouseY - 18) / 15, 0, 3);
                        if (ev.mouseButton == SysMouseButton::Right) {
                            if (_heroCustomStats[row] > _heroBaseStats[row]) {
                                _heroCustomStats[row]--;
                                _heroBonusPoints++;
                            }
                        } else if (_heroBonusPoints > 0 && _heroCustomStats[row] < 10) {
                            _heroCustomStats[row]++;
                            _heroBonusPoints--;
                        }
                    } else if (_mouseY >= 176 && _mouseX < 92 && _heroBonusPoints == 0 && _heroSelected >= 0) {
                        _audio.stopAllPcm();
                        startNewGame(_heroSelected);
                    } else if (_mouseY >= 176 && _mouseX >= 92 && _mouseX < 184) {
                        // Cancel Customize -> return to More Detail
                        _heroCustomizeMode = false;
                    }
                } else if (_heroDetailOpen) {
                    // Exact ANVIL.EXE 0x297e2..0x2982e More Detail buttons: Accept (1,177), Cancel (93,177), Customize (185,177)
                    if (_mouseY >= 176 && _mouseX < 92 && _heroSelected >= 0) {
                        _audio.stopAllPcm();
                        startNewGame(_heroSelected);
                    } else if (_mouseY >= 176 && _mouseX >= 92 && _mouseX < 184) {
                        _heroDetailOpen = false;
                    } else if (_mouseY >= 176 && _mouseX >= 184 && _mouseX < 276 && _heroSelected >= 0) {
                        // Enter Customize Stats mode (0x2a088: mode=1 base stats, 10 bonus points)
                        readHeroPresetStats(_heroSelected, _heroBaseStats[0], _heroBaseStats[1], _heroBaseStats[2], _heroBaseStats[3], 1);
                        _heroCustomStats = _heroBaseStats;
                        _heroBonusPoints = 10;
                        _heroCustomizeMode = true;
                    } else if (_mouseY < 176) {
                        // Clicking another champion in More Detail switches champion's stats (0x29fe3)
                        _heroSelected = heroAtX(_mouseX);
                        _heroHover = _heroSelected;
                    }
                } else if (_heroSelected >= 0 && _mouseY >= 176 && _mouseX < 92) {
                    // Authentic "Accept" button (bottom-left, 0x2971f)
                    _audio.stopAllPcm();
                    startNewGame(_heroSelected);
                } else if (_heroSelected >= 0 && _mouseY >= 176 && _mouseX >= 92 && _mouseX < 184) {
                    // Authentic "More Detail" button (0x2973a)
                    _heroDetailOpen = true;
                } else if (_mouseY < 176) {
                    // Select champion using exact visual spans, play animation once + voice RES.007[142 + hero*2] (ANVIL.EXE 0x29fc6)
                    _heroSelected = heroAtX(_mouseX);
                    _heroHover = _heroSelected;
                    _heroDetailOpen = false;
                    _heroCustomizeMode = false;
                    _heroAnimActive = true;
                    _heroAnimFrame = 0;
                    _heroAnimTimerMs = 0;
                    _audio.stopAllPcm();
                    playSpeech(static_cast<uint16_t>(142 + _heroSelected * 2));
                }
            } else if (_mode == GameMode::Dialogue) {
                // Exact ANVIL.EXE 0x372f4..0x374fa + RES.001[213] hotspot mask:
                // Right-click exits dialogue (0x3730c -> 0x365bc).
                // Left-click while speaking skips to next line; otherwise selects topic row at x=276..319, y=36+row*10.
                if (ev.mouseButton == SysMouseButton::Right) {
                    _audio.stopSpeech();
                    _dialogueQueue.clear();
                    _dialogueSpeaking = false;
                    _dialoguePendingExit = false;
                    _encounterVm.endEncounter();
                } else if (ev.mouseButton == SysMouseButton::Left) {
                    if (_dialogueSpeaking) {
                        _audio.stopSpeech();
                        advanceDialogueQueue();
                    } else if (_mouseX >= 276 && _mouseY >= 36 && _mouseY < 196) {
                        int row = (_mouseY - 36) / 10;
                        auto vis = _encounterVm.visibleTopics();
                        if (row >= 0 && static_cast<size_t>(row) < vis.size()) {
                            _dialogueSlidingTopic = vis[row].label;
                            _dialogueSlideY = 37 + row * 10;
                            _dialogueSlideAccumMs = 0;
                            _encounterVm.selectTopic(row);
                        }
                    }
                }
            } else if (_mode == GameMode::Options) {
                // Exact ANVIL.EXE 0x3babc..0x3be80 + RES.001[219] Options screen hotspots
                if (ev.mouseButton == SysMouseButton::Right) {
                    if (_mouseX >= 247 && _mouseX <= 276 && _mouseY >= 160) {
                        playSfx(aod::SFX_UI_CLICK);
                        loadGame(0);
                    } else {
                        _mode = GameMode::Dungeon;
                        _renderer.onLevelLoaded(_level);
                    }
                } else if (ev.mouseButton == SysMouseButton::Left) {
                    if (_mouseX >= 247 && _mouseX <= 273 && _mouseY <= 27) {
                        // id=6: goto character sheet / Inventory
                        playSfx(aod::SFX_UI_CLICK);
                        _mode = GameMode::Inventory;
                    } else if (_mouseX >= 274 && _mouseY <= 27) {
                        // id=7: goto gaming screen / Dungeon
                        playSfx(aod::SFX_UI_CLICK);
                        _mode = GameMode::Dungeon;
                        _renderer.onLevelLoaded(_level);
                    } else if (_mouseX >= 277 && _mouseY >= 160) {
                        // id=5: goto automap
                        playSfx(aod::SFX_UI_CLICK);
                        _mode = GameMode::Automap;
                    } else if (_mouseX >= 247 && _mouseX <= 276 && _mouseY >= 160) {
                        // id=3: save/restore game screen (ANVIL.EXE 0x3b0d5)
                        playSfx(aod::SFX_UI_CLICK);
                        _saveLoadFromTitle = false;
                        _mode = GameMode::SaveLoad;
                    } else if (_mouseX >= 5 && _mouseX <= 106 && _mouseY >= 30 && _mouseY <= 41) {
                        // id=16: toggle hands (0x08)
                        playSfx(aod::SFX_UI_CLICK); _optFlags ^= aod::OPT_SHOW_HANDS; saveOptions();
                    } else if (_mouseX >= 5 && _mouseX <= 106 && _mouseY >= 42 && _mouseY <= 55) {
                        // id=17: toggle spells (0x10)
                        playSfx(aod::SFX_UI_CLICK); _optFlags ^= aod::OPT_SHOW_SPELLS; saveOptions();
                    } else if (_mouseX >= 5 && _mouseX <= 106 && _mouseY >= 56 && _mouseY <= 69) {
                        // id=18: toggle automap (0x20)
                        playSfx(aod::SFX_UI_CLICK); _optFlags ^= aod::OPT_SHOW_AUTOMAP; saveOptions();
                    } else if (_mouseX >= 5 && _mouseX <= 106 && _mouseY >= 70 && _mouseY <= 95) {
                        // id=19: toggle icon slide (0x02)
                        playSfx(aod::SFX_UI_CLICK); _optFlags ^= aod::OPT_ICON_SLIDE; saveOptions();
                    } else if (_mouseX >= 5 && _mouseX <= 106 && _mouseY >= 133 && _mouseY <= 161) {
                        // id=20: automap output to printer (set 0x04)
                        playSfx(aod::SFX_UI_CLICK); _optFlags |= aod::OPT_MAP_PRINTER; saveOptions();
                    } else if (_mouseX >= 5 && _mouseX <= 106 && _mouseY >= 162 && _mouseY <= 189) {
                        // id=21: automap output to disk (clear 0x04)
                        playSfx(aod::SFX_UI_CLICK); _optFlags &= ~aod::OPT_MAP_PRINTER; saveOptions();
                    } else if (_mouseX >= 117 && _mouseX <= 242 && _mouseY >= 168 && _mouseY <= 181) {
                        // id=22: toggle voices (0x40)
                        playSfx(aod::SFX_UI_CLICK); _optFlags ^= aod::OPT_VOICES;
                        if (!(_optFlags & aod::OPT_VOICES)) _optFlags |= aod::OPT_SUBTITLES; // ANVIL.EXE 0x3bcc0: keep subtitles on if voices off
                        saveOptions();
                    } else if (_mouseX >= 117 && _mouseX <= 242 && _mouseY >= 182 && _mouseY <= 194) {
                        // id=23: toggle subtitles (0x80)
                        playSfx(aod::SFX_UI_CLICK); _optFlags ^= aod::OPT_SUBTITLES; saveOptions();
                    } else if (_mouseX >= 143 && _mouseX <= 166 && _mouseY >= 48 && _mouseY <= 140) {
                        // id=32: volume slider (0..80)
                        _optDragSlider = 1;
                        _optVolume = std::clamp(80 - (_mouseY - 53), 0, 80);
                        applyOptionsAudio();
                    } else if (_mouseX >= 211 && _mouseX <= 234 && _mouseY >= 48 && _mouseY <= 140) {
                        // id=33: balance slider (-40..+40)
                        _optDragSlider = 2;
                        _optBalance = std::clamp(40 - (_mouseY - 53), -40, 40);
                        applyOptionsAudio();
                    } else if (_mouseX >= 275 && _mouseX <= 298 && _mouseY >= 62 && _mouseY <= 154) {
                        // id=34: brightness slider (-40..+40)
                        _optDragSlider = 3;
                        _optBrightness = std::clamp(40 - (_mouseY - 67), -40, 40);
                        _video.setBrightness(static_cast<int8_t>(_optBrightness));
                    }
                }
            } else if (_mode == GameMode::SaveLoad) {
                // Exact ANVIL.EXE 0x3b05e..0x3b31d + RES.001[218] Save/Load screen hotspots
                if (ev.mouseButton == SysMouseButton::Right) {
                    _mode = _saveLoadFromTitle ? GameMode::TitleMenu : GameMode::Dungeon;
                    if (_mode == GameMode::Dungeon) _renderer.onLevelLoaded(_level);
                } else if (ev.mouseButton == SysMouseButton::Left) {
                    if (_mouseX <= 72 && _mouseY <= 26) {
                        // id=8: goto main menu
                        playSfx(aod::SFX_UI_CLICK);
                        _mode = GameMode::TitleMenu;
                        playMusic(aod::MUSIC_TITLE_THEME);
                    } else if (!_saveLoadFromTitle && _mouseX >= 247 && _mouseX <= 273 && _mouseY <= 26) {
                        // id=6: goto character sheet
                        playSfx(aod::SFX_UI_CLICK);
                        _mode = GameMode::Inventory;
                    } else if (_mouseX >= 274 && _mouseY <= 26) {
                        // id=7: goto game (or title menu if opened from title)
                        playSfx(aod::SFX_UI_CLICK);
                        _mode = _saveLoadFromTitle ? GameMode::TitleMenu : GameMode::Dungeon;
                        if (_mode == GameMode::Dungeon) _renderer.onLevelLoaded(_level);
                    } else if (!_saveLoadFromTitle && _mouseX <= 72 && _mouseY >= 27 && _mouseY <= 105) {
                        // id=4: save game into highlighted slot
                        playSfx(aod::SFX_UI_CLICK);
                        saveGame(_saveSelected);
                    } else if (_mouseX >= 247 && _mouseY >= 27 && _mouseY <= 105) {
                        // id=5: restore game from highlighted slot
                        playSfx(aod::SFX_UI_CLICK);
                        if (loadGame(_saveSelected)) _saveLoadFromTitle = false;
                    } else if (_mouseX >= 12 && _mouseX <= 43 && _mouseY >= 118 && _mouseY <= 153) {
                        // id=2: scroll saves up
                        playSfx(aod::SFX_UI_CLICK);
                        if (_saveScroll > 0) _saveScroll--;
                    } else if (_mouseX >= 12 && _mouseX <= 43 && _mouseY >= 154 && _mouseY <= 188) {
                        // id=3: scroll saves down
                        playSfx(aod::SFX_UI_CLICK);
                        if (_saveScroll < 5) _saveScroll++;
                    } else if (_mouseX >= 48 && _mouseX <= 315 && _mouseY >= 111 && _mouseY <= 195) {
                        // id=16..20: select save slot
                        int row = std::clamp((_mouseY - 111) / 17, 0, 4);
                        _saveSelected = std::clamp(_saveScroll + row, 0, 9);
                        playSfx(aod::SFX_UI_CLICK);
                    }
                }
            } else if (_mode == GameMode::Dungeon) {
                if (ev.mouseButton == SysMouseButton::Left) {
                    // HUD click targets (matching DOSBox!)
                    if (_mouseX >= 276 && _mouseY < 44) {
                        playSfx(aod::SFX_UI_CLICK);
                        _mode = GameMode::Inventory;
                    } else if (_mouseX >= 276 && _mouseX < 297 && _mouseY >= 44 && _mouseY < 70) {
                        meleeAttack();
                    } else if (_mouseX >= 297 && _mouseY >= 44 && _mouseY < 70) {
                        castSpell();
                    } else if (_mouseX >= 276 && _mouseY >= 150) {
                        playSfx(aod::SFX_UI_CLICK);
                        _mode = GameMode::Automap;
                    } else if (_mouseX < 70) {
                        turn(-1);
                    } else if (_mouseX >= 250) {
                        turn(1);
                    } else if (_mouseY >= 176) {
                        tryMove(-1, 0);
                    } else {
                        // Center viewport: attack monster, interact door/chest/switch/NPC/stairs/item, or walk forward
                        int curId = computeDungeonCursor();
                        if (curId == 19) meleeAttack();
                        else if (curId == 15 || curId == 18) interactAhead();
                        else tryMove(1, 0);
                    }
                } else if (ev.mouseButton == SysMouseButton::Right) {
                    if (_mouseX >= 297 && _mouseY >= 44 && _mouseY < 70) {
                        // Right-click HUD Spell Orb box to cycle known spells in-game
                        cycleSpellbook(1);
                        playSfx(aod::SFX_UI_CLICK);
                        if (_player.selectedSpellBookIdx >= 0) {
                            logMessage("Spell: " + spellName(_player.selectedSpellBookIdx).substr(0, 36));
                        }
                    } else {
                        int curId = computeDungeonCursor();
                        if (curId == 15 || curId == 18) interactAhead();
                        else castSpell();
                    }
                }
            } else if (_mode == GameMode::Inventory) {
                // Exact ANVIL.EXE RES.001[204] 19-hotspot click-to-hold Inventory behaviour
                if (_mouseX >= 274 && _mouseY <= 27) {
                    // id=6: goto gaming screen
                    playSfx(aod::SFX_UI_CLICK);
                    returnHeldItemToBag();
                    _mode = GameMode::Dungeon;
                    _renderer.onLevelLoaded(_level);
                } else if (_mouseX >= 247 && _mouseX <= 273 && _mouseY <= 27) {
                    // id=5: goto magic / Spellbook
                    playSfx(aod::SFX_UI_CLICK);
                    returnHeldItemToBag();
                    _mode = GameMode::Spellbook;
                } else if (_mouseX >= 276 && _mouseY >= 160) {
                    // id=22: goto automap
                    playSfx(aod::SFX_UI_CLICK);
                    returnHeldItemToBag();
                    _mode = GameMode::Automap;
                } else if (_mouseX >= 247 && _mouseX <= 275 && _mouseY >= 129 && _mouseY <= 153) {
                    // id=15: goto journal
                    playSfx(aod::SFX_UI_CLICK);
                    returnHeldItemToBag();
                    _mode = GameMode::Journal;
                } else if (_mouseX >= 247 && _mouseX <= 275 && _mouseY >= 154 && _mouseY <= 176) {
                    // id=19: goto options
                    playSfx(aod::SFX_UI_CLICK);
                    returnHeldItemToBag();
                    _mode = GameMode::Options;
                } else if (_mouseX >= 247 && _mouseX <= 275 && _mouseY >= 177) {
                    // id=20: save/restore game
                    playSfx(aod::SFX_UI_CLICK);
                    returnHeldItemToBag();
                    _saveLoadFromTitle = false;
                    _mode = GameMode::SaveLoad;
                } else if (_mouseX >= 121 && _mouseX <= 246 && _mouseY >= 129 && _mouseY <= 148) {
                    // id=9..14: 6 category tabs (21 px each)
                    playSfx(aod::SFX_UI_CLICK);
                    _invTab = std::clamp((_mouseX - 121) / 21, 0, 5);
                } else if (_mouseX >= 6 && _mouseX <= 48 && _mouseY >= 40 && _mouseY <= 50) {
                    // id=1: display health/spell stats
                    playSfx(aod::SFX_UI_CLICK);
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "HP: %d/%d   SP: %d/%d", _player.hp, _player.maxHp, _player.sp, _player.maxSp);
                    _invInfoText = buf;
                } else if (_mouseX >= 54 && _mouseX <= 80 && _mouseY >= 20 && _mouseY <= 50) {
                    // id=3: examine held object (exact RES.000[0x03F8 + id] description table)
                    playSfx(aod::SFX_UI_CLICK);
                    if (_heldItem >= 0) {
                        uint16_t id = static_cast<uint16_t>(_heldItem);
                        int wt = (id < 250) ? RpgTables::ITEM_WEIGHT[id] : 1;
                        std::string extra;
                        if (id <= 0x07) extra = " AC:" + std::to_string(RpgTables::ARMOR_AC[id]);
                        else if (id >= 0x08 && id <= 0x1C) {
                            const auto& wd = RpgTables::WEAPON_DMG[std::min<int>(id - 8, 20)];
                            extra = " Dmg:" + std::to_string(wd.minDmg) + "-" + std::to_string(wd.maxDmg);
                        }
                        std::string desc = _res.getString(static_cast<uint16_t>(0x03F8 + id));
                        if (!desc.empty()) extra += " - " + desc.substr(0, 26);
                        _invInfoText = itemName(id) + " (" + std::to_string(wt) + "Kg)" + extra;
                    } else {
                        _invInfoText = "Pick an item to examine.";
                    }
                } else if (_mouseX >= 85 && _mouseX <= 111 && _mouseY >= 20 && _mouseY <= 50) {
                    // id=4: use held object (keep on cursor if non-consumable quest/key/scroll/container item!)
                    if (_heldItem >= 0) {
                        uint16_t id = static_cast<uint16_t>(_heldItem);
                        playSfx(aod::SFX_ITEM_PICKUP);
                        if (useItemById(id)) _heldItem = -1;
                    }
                } else if (_mouseX >= 254 && _mouseX <= 313 && _mouseY >= 33 && _mouseY <= 112) {
                    // id=7: Container / Pouch pane (ANVIL.EXE 0x24af4..0x24b7c, 2x3 slots)
                    playSfx(aod::SFX_ITEM_PICKUP);
                    if (_openContainerId >= 0) {
                        auto& cont = _player.containerContents[static_cast<uint16_t>(_openContainerId)];
                        int col = std::clamp((_mouseX - 254) / 29, 0, 1);
                        int row = std::clamp((_mouseY - 33) / 26, 0, 2);
                        size_t cidx = static_cast<size_t>(row * 2 + col);
                        if (_heldItem < 0) {
                            if (cidx < cont.size()) {
                                _heldItem = static_cast<int16_t>(cont[cidx]);
                                cont.erase(cont.begin() + static_cast<ptrdiff_t>(cidx));
                                _invInfoText = itemName(static_cast<uint16_t>(_heldItem));
                            }
                        } else if (_heldItem != _openContainerId && !(_heldItem >= 0x73 && _heldItem <= 0x78)) {
                            if (cidx < cont.size()) {
                                uint16_t swapped = cont[cidx];
                                cont[cidx] = static_cast<uint16_t>(_heldItem);
                                _heldItem = static_cast<int16_t>(swapped);
                            } else if (cont.size() < 6) {
                                cont.push_back(static_cast<uint16_t>(_heldItem));
                                _heldItem = -1;
                            }
                        } else {
                            _invInfoText = "Cannot put a container inside itself.";
                        }
                    } else if (_heldItem >= 0x73 && _heldItem <= 0x78) {
                        _openContainerId = _heldItem;
                        _invInfoText = "Opened: " + itemName(static_cast<uint16_t>(_heldItem));
                    } else {
                        _invInfoText = "To open a container, use it.";
                    }
                } else if (_mouseX >= 4 && _mouseX <= 116 && _mouseY >= 51 && _mouseY <= 196) {
                    // id=8: paperdoll put on / take off objects (armor, weapon, amulet)
                    playSfx(aod::SFX_ITEM_PICKUP);
                    if (_heldItem >= 0) {
                        uint16_t id = static_cast<uint16_t>(_heldItem);
                        if (id <= 0x07) {
                            int16_t prev = _player.equippedArmor;
                            _player.equippedArmor = static_cast<int16_t>(id);
                            _heldItem = prev;
                            _invInfoText = "Equipped: " + itemName(id);
                        } else if ((id >= 0x08 && id <= 0x1B) || id == 0xC2) {
                            int16_t prev = _player.equippedWeapon;
                            _player.equippedWeapon = static_cast<int16_t>(id);
                            _heldItem = prev;
                            _invInfoText = "Equipped: " + itemName(id);
                        } else if (id >= 0x97 && id <= 0xA1) {
                            int16_t prev = _player.equippedAmulet;
                            _player.equippedAmulet = static_cast<int16_t>(id);
                            _heldItem = prev;
                            _invInfoText = "Wore: " + itemName(id);
                        } else {
                            _invInfoText = "Cannot equip " + itemName(id);
                        }
                    } else {
                        if (_player.equippedWeapon >= 0) {
                            _heldItem = _player.equippedWeapon;
                            _player.equippedWeapon = -1;
                            _invInfoText = "Unequipped: " + itemName(static_cast<uint16_t>(_heldItem));
                        } else if (_player.equippedArmor >= 0) {
                            _heldItem = _player.equippedArmor;
                            _player.equippedArmor = -1;
                            _invInfoText = "Unequipped: " + itemName(static_cast<uint16_t>(_heldItem));
                        } else if (_player.equippedAmulet >= 0) {
                            _heldItem = _player.equippedAmulet;
                            _player.equippedAmulet = -1;
                            _invInfoText = "Removed: " + itemName(static_cast<uint16_t>(_heldItem));
                        }
                    }
                } else if (_mouseX >= 276 && _mouseY >= 129 && _mouseY <= 159) {
                    // id=21: drop held item (or last bag item if empty-handed)
                    if (_heldItem >= 0) {
                        uint16_t id = static_cast<uint16_t>(_heldItem);
                        _heldItem = -1;
                        dropItemToFloor(id);
                    } else if (!_player.inventory.empty()) {
                        uint16_t id = _player.inventory.back();
                        _player.inventory.pop_back();
                        dropItemToFloor(id);
                    }
                } else if (_mouseX >= 126 && _mouseX <= 242 && _mouseY >= 16 && _mouseY <= 116) {
                    // id=23: backpack 4x3 grid — Left-click picks up / puts down / swaps with cursor; Right-click quick-uses
                    int col = std::clamp((_mouseX - 126) / 28, 0, 3);
                    int row = std::clamp((_mouseY - 18) / 28, 0, 2);
                    size_t idx = static_cast<size_t>(row * 4 + col);
                    if (ev.mouseButton == SysMouseButton::Right && _heldItem < 0) {
                        if (idx < _player.inventory.size()) {
                            playSfx(aod::SFX_ITEM_PICKUP);
                            useInventoryItem(idx);
                        }
                    } else {
                        playSfx(aod::SFX_ITEM_PICKUP);
                        if (_heldItem < 0) {
                            if (idx < _player.inventory.size()) {
                                _heldItem = static_cast<int16_t>(_player.inventory[idx]);
                                _player.inventory.erase(_player.inventory.begin() + static_cast<ptrdiff_t>(idx));
                                _invInfoText = itemName(static_cast<uint16_t>(_heldItem));
                            }
                        } else {
                            if (idx < _player.inventory.size()) {
                                uint16_t swapped = _player.inventory[idx];
                                _player.inventory[idx] = static_cast<uint16_t>(_heldItem);
                                _heldItem = static_cast<int16_t>(swapped);
                            } else {
                                _player.inventory.push_back(static_cast<uint16_t>(_heldItem));
                                _heldItem = -1;
                            }
                        }
                    }
                } else if (ev.mouseButton == SysMouseButton::Right) {
                    returnHeldItemToBag();
                    _mode = GameMode::Dungeon;
                    _renderer.onLevelLoaded(_level);
                }
            } else if (_mode == GameMode::Automap) {
                // Exact ANVIL.EXE RES.001[208]: left-drag pans map canvas (x < 248); right-click or mini-viewport returns to Dungeon
                if (ev.mouseButton == SysMouseButton::Right) {
                    _automapPanX = _automapPanY = 0;
                    _automapDragging = false;
                    _mode = GameMode::Dungeon;
                    _renderer.onLevelLoaded(_level);
                } else if (_mouseX < 248) {
                    _automapDragging = true;
                    _automapDragStartX = _mouseX;
                    _automapDragStartY = _mouseY;
                    _automapDragOrigPanX = _automapPanX;
                    _automapDragOrigPanY = _automapPanY;
                } else if (_mouseX >= 248 && _mouseX < 274 && _mouseY < 28) {
                    playSfx(aod::SFX_UI_CLICK);
                    _automapPanX = _automapPanY = 0;
                    _mode = GameMode::Inventory;
                } else if (_mouseX >= 254 && _mouseX < 286 && _mouseY >= 180) {
                    playSfx(aod::SFX_UI_CLICK);
                    _saveLoadFromTitle = false;
                    _mode = GameMode::SaveLoad;
                } else if (_mouseX >= 286 && _mouseY >= 180 && !_anvilDat.outside.empty()) {
                    playSfx(aod::SFX_UI_CLICK);
                    _automapPanX = _automapPanY = 0;
                    _mode = GameMode::Outside;
                } else {
                    playSfx(aod::SFX_UI_CLICK);
                    _automapPanX = _automapPanY = 0;
                    _mode = GameMode::Dungeon;
                    _renderer.onLevelLoaded(_level);
                }
            } else if (_mode == GameMode::Spellbook) {
                // Exact RES.001[207] Spellbook hotspots: (0..40) prev known spell, (200..231,10..43) next known spell, (268..314) close
                if (ev.mouseButton == SysMouseButton::Right || _mouseX >= 268) {
                    playSfx(aod::SFX_UI_CLICK);
                    _mode = GameMode::Dungeon;
                    _renderer.onLevelLoaded(_level);
                } else if (_mouseX <= 50) {
                    cycleSpellbook(-1);
                    playSfx(306);
                } else if (_mouseX >= 198 && _mouseX < 268) {
                    cycleSpellbook(1);
                    playSfx(306);
                } else {
                    playSfx(aod::SFX_UI_CLICK);
                    _mode = GameMode::Dungeon;
                    _renderer.onLevelLoaded(_level);
                }
            } else if (_mode == GameMode::Outside) {
                // Exact ANVIL.EXE RES.001[209] (no exit: left 0..159, right 160..275) & RES.001[210] (has exit: left 0..49, fwd 50..247, right 248..275)
                if (_mouseX >= 276 && _mouseY < 36) {
                    playSfx(aod::SFX_UI_CLICK);
                    _mode = GameMode::Inventory;
                } else if (_mouseX >= 276 && _mouseY >= 150) {
                    playSfx(aod::SFX_UI_CLICK);
                    _mode = GameMode::Automap;
                } else if (outsideCanMoveForward()) {
                    if (_mouseX < 50) _player.outsideHeading = (_player.outsideHeading + 15) & 15;
                    else if (_mouseX >= 248) _player.outsideHeading = (_player.outsideHeading + 1) & 15;
                    else travelOutside();
                } else {
                    if (_mouseX < 160) _player.outsideHeading = (_player.outsideHeading + 15) & 15;
                    else _player.outsideHeading = (_player.outsideHeading + 1) & 15;
                }
            } else if (_mode == GameMode::GameOver) {
                playSfx(aod::SFX_UI_CLICK);
                if (_mouseY >= 96 && _mouseY < 120) {
                    if (!loadGame(0)) _mode = GameMode::TitleMenu;
                } else {
                    _mode = GameMode::TitleMenu;
                    playMusic(aod::MUSIC_TITLE_THEME);
                }
            } else if (_mode == GameMode::ScrollReader) {
                playSfx(aod::SFX_UI_CLICK);
                _mode = _scrollReaderReturnMode;
                if (_mode == GameMode::Dungeon) _renderer.onLevelLoaded(_level);
            } else if (_mode == GameMode::Journal) {
                // Exact ANVIL.EXE 0x31db1 + RES.001[207] Journal hotspots:
                // id=3 (0,0)-(40,199): Previous page; id=2 (200,10)-(231,43): Next page; id=1 (268,48)-(314,151): Close book
                if (ev.mouseButton == SysMouseButton::Right || (_mouseX >= 268 && _mouseX <= 314 && _mouseY >= 48 && _mouseY <= 151)) {
                    playSfx(aod::SFX_UI_CLICK);
                    _mode = GameMode::Dungeon;
                    _renderer.onLevelLoaded(_level);
                } else if (_mouseX <= 40) {
                    if (_journalPage > 0) { _journalPage--; playSfx(306); }
                } else if (_mouseX >= 200 && _mouseX <= 231 && _mouseY >= 10 && _mouseY <= 43) {
                    if (_journalPage + 1 < static_cast<int>(_player.journal.size())) { _journalPage++; playSfx(306); }
                }
            } else if (_mode == GameMode::LevelUp) {
                // Authentic ANVIL.EXE 0x3dc5e skill allocation clicks:
                // Left column (x=22..154): 4 weapon skills at y=58+i*22; Right column (x=166..298): 7 magic schools at y=58+i*15
                if (_mouseY >= 168 && _mouseX >= 110 && _mouseX <= 210) {
                    playSfx(aod::SFX_UI_CLICK);
                    _mode = GameMode::Dungeon;
                    _renderer.onLevelLoaded(_level);
                } else if (_mouseX >= 22 && _mouseX <= 154 && _mouseY >= 54 && _mouseY < 142) {
                    int row = (_mouseY - 54) / 22;
                    _levelUpCursor = row;
                    if (ev.mouseButton == SysMouseButton::Left && _player.skillPoints > 0 && _player.weaponSkills[row] < 10) {
                        _player.weaponSkills[row]++;
                        _player.skillPoints--;
                        playSfx(aod::SFX_UI_CLICK);
                    } else if (ev.mouseButton == SysMouseButton::Right && _player.weaponSkills[row] > 1) {
                        _player.weaponSkills[row]--;
                        _player.skillPoints++;
                        playSfx(aod::SFX_UI_CLICK);
                    }
                } else if (_mouseX >= 166 && _mouseX <= 298 && _mouseY >= 54 && _mouseY < 159) {
                    int row = (_mouseY - 54) / 15;
                    _levelUpCursor = 4 + row;
                    if (ev.mouseButton == SysMouseButton::Left && _player.skillPoints > 0 && _player.magicSchools[row] < 10) {
                        _player.magicSchools[row]++;
                        _player.skillPoints--;
                        playSfx(aod::SFX_UI_CLICK);
                    } else if (ev.mouseButton == SysMouseButton::Right && _player.magicSchools[row] > 0) {
                        _player.magicSchools[row]--;
                        _player.skillPoints++;
                        playSfx(aod::SFX_UI_CLICK);
                    }
                } else if (ev.mouseButton == SysMouseButton::Right) {
                    _mode = GameMode::Dungeon;
                    _renderer.onLevelLoaded(_level);
                }
            }
        }
    }
}

void Game::update(uint32_t dtMs) {
    uint32_t now = sysGetTicksMs();

    if (_attackFlashMs > 0) _attackFlashMs = (dtMs >= _attackFlashMs) ? 0 : (_attackFlashMs - dtMs);
    if (_hurtFlashMs > 0)   _hurtFlashMs   = (dtMs >= _hurtFlashMs)   ? 0 : (_hurtFlashMs - dtMs);
    if (_toastTimerMs > 0)  _toastTimerMs  = (dtMs >= _toastTimerMs)  ? 0 : (_toastTimerMs - dtMs);

    if (_mode == GameMode::HeroSelect && _heroAnimActive && _heroSelected >= 0) {
        // Exact ANVIL.EXE 0x66b56 animation lengths per champion
        static constexpr int HERO_ANIM_LEN[5] = {19, 16, 22, 13, 33};
        _heroAnimTimerMs += dtMs;
        if (_heroAnimTimerMs >= 75) {
            _heroAnimTimerMs = 0;
            _heroAnimFrame++;
            int maxStep = HERO_ANIM_LEN[std::clamp(_heroSelected, 0, 4)];
            if (_heroAnimFrame >= maxStep) {
                _heroAnimFrame = 0;
                _heroAnimActive = false;
            }
        }
    }

    if (_mode == GameMode::Intro) {
        if (_dfa.isOpen()) {
            uint32_t elapsed = now - _dfaStartTick;
            uint32_t nextFrameDue = static_cast<uint32_t>(_dfa.currentFrame()) * _dfa.frameDelayMs();
            if (elapsed >= nextFrameDue) {
                if (!_dfa.stepFrame(_video)) {
                    advanceCutscene();
                }
            }
        } else {
            advanceCutscene();
        }
        return;
    }

    if (_mode == GameMode::Dialogue) {
        updateNpcs(now);
        // Exact ANVIL.EXE 0x35cc1..0x35cd1 selected topic slide-up & speech queue progression
        if (!_dialogueSlidingTopic.empty() && _dialogueSlideY > 37) {
            _dialogueSlideAccumMs += dtMs;
            while (_dialogueSlideAccumMs >= 16 && _dialogueSlideY > 37) {
                _dialogueSlideAccumMs -= 16;
                _dialogueSlideY--;
            }
        }
        if (_dialogueSpeaking) {
            _dialogueLineTimerMs += dtMs;
            bool speechDone = _audio.isMuted()
                ? (_dialogueLineTimerMs >= _dialogueLineMinMs)
                : (!_audio.isSpeechPlaying() && _dialogueLineTimerMs >= 400);
            if (speechDone) {
                advanceDialogueQueue();
            }
        }
        return;
    }

    if (_mode == GameMode::Dungeon) {
        if (_stepping) {
            _stepTimerMs += dtMs;
            uint32_t stepDelay = (totalCarryWeight() > effectiveStrength() * 10) ? 65 : 35;
            if (_stepTimerMs >= stepDelay) {
                _stepTimerMs = 0;
                if (_stepBack) {
                    _stepPhase--;
                    if (_stepPhase <= 0) {
                        _stepping = false;
                        _stepBack = false;
                        _stepPhase = 0;
                    }
                } else {
                    _stepPhase++;
                    if (_stepPhase > 3) {
                        _stepping = false;
                        _stepPhase = 0;
                        int ox = _player.x, oy = _player.y;
                        _player.x = _stepDestX;
                        _player.y = _stepDestY;
                        // Exact ANVIL.EXE 0x209d8..0x209fc: walking while encumbered accumulates exertion
                        int cw = totalCarryWeight();
                        if (cw > _player.strength * 8) {
                            _exertionPoints = std::min(5000, _exertionPoints + cw / 4);
                            _exertionDecayMs = 5000;
                        }
                        _triggerVm.onCellLeft(ox, oy);
                        if (!checkStairsAt(_player.x, _player.y)) {
                            _triggerVm.onCellEntered(_player.x, _player.y);
                        }
                    }
                }
            }
        }
        if (_turning) {
            _turnTimerMs += dtMs;
            if (_turnTimerMs >= 45) {
                _turnTimerMs = 0;
                _turnStepIdx++;
                if (_turnStepIdx >= 3) {
                    _turning = false;
                    _player.dir = _turnFinalDir;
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
                auto& bt = _level.things[i];
                if (bt.type == Thing::TYPE_TRAP && (bt.flags & 0x02u) && bt.aux >= 0 && bt.aux < 4) {
                    int nx = (bt.x + DIR_DX[bt.aux & 3]) & aod::MAP_MASK;
                    int ny = (bt.y + DIR_DY[bt.aux & 3]) & aod::MAP_MASK;
                    if (_level.isWalkable(nx, ny) && !(nx == _player.x && ny == _player.y)) {
                        int ox = bt.x, oy = bt.y;
                        _level.moveThing(i, nx, ny);
                        _triggerVm.onCellLeft(ox, oy);
                        _triggerVm.onCellEntered(nx, ny);
                    } else {
                        bt.flags &= ~0x02u;
                    }
                }
            }
        }

        // Exact ANVIL.EXE 0x1d017..0x1d04c: resting exertion recovery (-100 every 5s)
        if (_exertionPoints > 0) {
            if (_exertionDecayMs > dtMs) {
                _exertionDecayMs -= dtMs;
            } else {
                _exertionPoints = std::max(0, _exertionPoints - 100);
                _exertionDecayMs = 5000;
            }
        }

        // Exact ANVIL.EXE 0x33ec0..0x34055 first-person weapon swing animation & frame-2 hit impact
        if (_swingActive) {
            _swingTimerMs += dtMs;
            if (_swingTimerMs >= 65) {
                _swingTimerMs = 0;
                _swingFrame++;
                if (!_swingImpactDone && _swingFrame >= 2) {
                    _swingImpactDone = true;
                    resolveMeleeHit();
                }
                if (_swingFrame >= _swingNumFrames) {
                    if (!_swingImpactDone) {
                        _swingImpactDone = true;
                        resolveMeleeHit();
                    }
                    _swingActive = false;
                }
            }
        }

        // Decay active utility spell & potion buff timers
        auto decayBuff = [&](uint32_t& ms) { ms = (ms > dtMs) ? (ms - dtMs) : 0; };
        decayBuff(_player.graniteWardMs);
        decayBuff(_player.fireHavenMs);
        decayBuff(_player.reflectionsMs);
        decayBuff(_player.strengthBuffMs);
        decayBuff(_player.staminaBuffMs);
        decayBuff(_player.agilityBuffMs);
        decayBuff(_player.rageBuffMs);
        decayBuff(_player.shadowCloakMs);
        decayBuff(_player.soulLinkMs);

        static uint32_t regenAccum = 0;
        regenAccum += dtMs;
        if (regenAccum >= 2500) {
            regenAccum = 0;
            int spGain = (_player.equippedAmulet == 0xA0) ? 2 : 1; // Amulet of Power Regeneration
            int hpGain = (_player.equippedAmulet == 0xA1) ? 2 : 1; // Amulet of Strength and Hale
            if (_player.sp < _player.maxSp) _player.sp = std::min(_player.maxSp, _player.sp + spGain);
            if (_player.hp < _player.maxHp && !_player.poisoned) _player.hp = std::min(_player.maxHp, _player.hp + hpGain);
        }

        // Poison tick every 4 seconds when poisoned
        if (_player.poisoned) {
            static uint32_t poisonAccum = 0;
            poisonAccum += dtMs;
            if (poisonAccum >= 4000) {
                poisonAccum = 0;
                _player.hp = std::max(0, _player.hp - 2);
                _hurtFlashMs = 140;
                logMessage("Poison courses through your veins (-2 HP)!");
                if (_player.hp == 0) {
                    if (_player.soulLinkMs > 0) {
                        _player.soulLinkMs = 0;
                        _player.hp = std::max(1, _player.maxHp / 3);
                        _player.poisoned = false;
                        logMessage("Soul Link saves you from poison!");
                        return;
                    }
                    const char* failDfa = hasItemAnywhere(0xBB) ? "failendb.dfa" : "failenda.dfa";
                    if (_vfs.exists(failDfa)) playCutscene({failDfa}, GameMode::GameOver);
                    else _mode = GameMode::GameOver;
                    return;
                }
            }
        }

        updateMonsters(now);
    }
}

void Game::renderTitleMenu() {
    // Exact ANVIL.EXE 0x3bf32..0x3bff6: RES.001[202] frame 0 (base), frame 1 (Restore), frame 2 (Intro), frames 3..6 (hover)
    _video.clear(0);
    if (const D3GR* menuGr = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_TITLE_MENU_BG))) {
        if (menuGr->palette().present) _video.setPaletteFromD3GR(*menuGr);
        D3GRFrame f;
        if (menuGr->decodeFrame(0, f)) _video.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
        if (menuGr->numFrames() > 1 && menuGr->decodeFrame(1, f)) _video.blitFrame(f, 0, 0, 0, 7);
        if (menuGr->numFrames() > 2 && menuGr->decodeFrame(2, f)) _video.blitFrame(f, 0, 0, 0, 7);
        int hiFrame = 3 + std::clamp(_titleSelection, 0, 3);
        if (hiFrame < menuGr->numFrames() && menuGr->decodeFrame(static_cast<uint16_t>(hiFrame), f)) {
            _video.blitFrame(f, 0, 0, 0, 7);
        }
    }
    renderCursor();
}

void Game::renderHeroSelect() {
    _video.clear(0);
    // All 5 panels (RES.001[191..195]) are opaque and overlap adjacent panels horizontally.
    // Match DOSBox: all 5 champions stand idle (frame 0) in order 0..4; only a clicked champion plays their animation once on top!
    if (const D3GR* h0 = _renderer.getD3GR(makeResId(1, 191))) {
        if (h0->palette().present) _video.setPaletteFromD3GR(*h0);
    }
    D3GRFrame f;
    int animHero = (_heroAnimActive && _heroSelected >= 0) ? _heroSelected : -1;
    for (int i = 0; i < 5; ++i) {
        if (i == animHero) continue;
        if (const D3GR* h = _renderer.getD3GR(makeResId(1, static_cast<uint16_t>(191 + i)))) {
            if (h->decodeFrame(0, f)) _video.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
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
        if (const D3GR* ha = _renderer.getD3GR(makeResId(1, static_cast<uint16_t>(191 + animHero)))) {
            int step = std::clamp(_heroAnimFrame, 0, HERO_ANIM_LEN[animHero] - 1);
            uint16_t fi = std::min<uint16_t>(HERO_ANIM_SEQ[animHero][step], static_cast<uint16_t>(std::max(0, static_cast<int>(ha->numFrames()) - 1)));
            if (ha->decodeFrame(fi, f)) _video.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
        }
    }
    // Authentic ANVIL.EXE 0x29651..0x29970 Hero Select / More Detail / Customize overlays:
    // Buttons appear once the champion's selection animation finishes (matching DOSBox 06_after_hero.png — no arch-covering caption when subtitles are off!)
    if (_heroSelected >= 0 && !_heroAnimActive) {
        int h = std::clamp(_heroSelected, 0, 4);
        const D3GR* btns = _renderer.getD3GR(makeResId(1, 196));
        if (!_heroDetailOpen && !_heroCustomizeMode) {
            if (btns) {
                if (btns->numFrames() > 2 && btns->decodeFrame(2, f)) _video.blitFrame(f, 1, 177, 0, 7);
                if (btns->decodeFrame(0, f)) _video.blitFrame(f, 93, 177, 0, 7);
            }
        } else {
            // State 2 (More Detail, 0x29757) & State 3 (Customize, 0x29838):
            // Translucent dark box (25, 15, 270, 68 or 83) shaded with shadeTable(3) over the 5-hero hall!
            int boxH = _heroCustomizeMode ? 83 : 68;
            const uint8_t* darkLut = _video.shadeTable(3);
            uint8_t* fb = _video.fb();
            for (int y = 15; y < 15 + boxH && y < Video::SCREEN_H; ++y) {
                for (int x = 25; x < 25 + 270 && x < Video::SCREEN_W; ++x) {
                    fb[y * Video::SCREEN_W + x] = darkLut[fb[y * Video::SCREEN_W + x]];
                }
            }
            const D3GR* pipGr = _renderer.getD3GR(makeResId(1, 197)); // Exact ANVIL.EXE 0x297b7 stat pip sprite!
            D3GRFrame pipF;
            bool hasPip = (pipGr && pipGr->decodeFrame(0, pipF));
            std::array<int, 4> vals = _heroCustomStats;
            if (!_heroCustomizeMode) {
                readHeroPresetStats(h, vals[0], vals[1], vals[2], vals[3], 0);
            }
            static const char* FALLBACK_STAT[4] = {"Strength", "Stamina", "Agility", "Power"};
            for (int r = 0; r < 4; ++r) {
                int ry = 20 + r * 15;
                std::string lbl = _res.getString(static_cast<uint16_t>(647 + r)); // RES.000[0x287..0x28a]
                if (lbl.empty()) lbl = FALLBACK_STAT[r];
                _video.drawText(_fontWhite.numFrames() > 0 ? _fontWhite : _fontSmall, 30, ry, lbl + ":", 7);
                for (int p = 0; p < vals[r] && p < 10; ++p) {
                    if (hasPip) _video.blitFrame(pipF, 100 + p * 15, ry, 0, 7);
                    else _video.fillRect(100 + p * 15, ry + 2, 10, 10, 60);
                }
            }
            if (_heroCustomizeMode) {
                std::string dispName = _heroCustomName.empty()
                    ? (_res.getString(static_cast<uint16_t>(733 + h)).empty() ? std::string(HERO_NAMES[h]) : _res.getString(static_cast<uint16_t>(733 + h)))
                    : _heroCustomName;
                const D3GR& nf = (_fontGold.numFrames() > 0) ? _fontGold : _fontSmall;
                _video.drawText(nf, 160 - _video.measureText(nf, dispName + "_") / 2, 3, dispName + "_", 7);
                std::string bLbl = _res.getString(646); // RES.000[0x286] Bonus Points
                if (bLbl.empty()) bLbl = "Bonus";
                _video.drawText(_fontWhite.numFrames() > 0 ? _fontWhite : _fontSmall, 30, 83, bLbl, 7);
                for (int p = 0; p < _heroBonusPoints && p < 10; ++p) {
                    if (hasPip) _video.blitFrame(pipF, 100 + p * 15, 83, 0, 7);
                    else _video.fillRect(100 + p * 15, 83 + 2, 10, 10, 60);
                }
                if (btns) {
                    if (_heroBonusPoints == 0 && btns->numFrames() > 6 && btns->decodeFrame(6, f)) _video.blitFrame(f, 1, 177, 0, 7);
                    if (btns->numFrames() > 4 && btns->decodeFrame(4, f)) _video.blitFrame(f, 93, 177, 0, 7);
                }
            } else if (btns) {
                if (btns->numFrames() > 2 && btns->decodeFrame(2, f)) _video.blitFrame(f, 1, 177, 0, 7);
                if (btns->numFrames() > 4 && btns->decodeFrame(4, f)) _video.blitFrame(f, 93, 177, 0, 7);
                if (btns->numFrames() > 8 && btns->decodeFrame(8, f)) _video.blitFrame(f, 185, 177, 0, 7);
            }
        }
    }
    renderCursor();
}

void Game::renderHud() {
    D3GRFrame f;
    // Exact ANVIL.EXE 0x33ec0 first-person weapon swing animation (RES.006[10..33]) over the 3D viewport
    if (_swingActive) {
        if (const D3GR* wgr = _renderer.getD3GR(_swingResId)) {
            D3GRFrame wf;
            uint16_t fi = std::min<uint16_t>(_swingFrame, static_cast<uint16_t>(std::max<int>(0, static_cast<int>(wgr->numFrames()) - 1)));
            if (wgr->decodeFrame(fi, wf) && !wf.pixels.empty()) {
                const D3GRPalette* palOv = wgr->palette().present ? &wgr->palette() : nullptr;
                _video.blitFrameScaled(wf, 0, 0, 0x10000, 0x10000, 0, 7, palOv);
            }
        }
    }
    if (_hurtFlashMs > 0) {
        _video.drawRect(0, 0, Video::SCREEN_W, Video::SCREEN_H, 130);
        _video.drawRect(1, 1, Video::SCREEN_W - 2, Video::SCREEN_H - 2, 130);
    }

    // Translucent hand-box interiors (darken dungeon pixels beneath hand boxes via shadeTable(4), matching DOSBox 08_check.png!)
    const bool showHands   = (_optFlags & aod::OPT_SHOW_HANDS) != 0;
    const bool showSpells  = (_optFlags & aod::OPT_SHOW_SPELLS) != 0;
    const bool showAutomap = (_optFlags & aod::OPT_SHOW_AUTOMAP) != 0;
    const uint8_t* darkLut = _video.shadeTable(4);
    uint8_t* fb = _video.fb();
    for (int y = 45; y <= 63; ++y) {
        if (showHands)  for (int x = 278; x <= 296; ++x) fb[y * Video::SCREEN_W + x] = darkLut[fb[y * Video::SCREEN_W + x]];
        if (showSpells) for (int x = 299; x <= 318; ++x) fb[y * Video::SCREEN_W + x] = darkLut[fb[y * Video::SCREEN_W + x]];
    }
    if (const D3GR* hudGr = _renderer.getD3GR(makeResId(1, 77))) {
        if (hudGr->decodeFrame(0, f)) _video.blitFrame(f, 0, 0, 0, 7);  // Portrait gold frame (277,1)
        if ((showHands || showSpells) && hudGr->numFrames() > 23 && hudGr->decodeFrame(23, f)) _video.blitFrame(f, 0, 0, 0, 7);
        if (showAutomap && hudGr->decodeFrame(2, f)) _video.blitFrame(f, 0, 0, 0, 7);  // Minimap parchment (280,164)
    }

    // Authentic 40x32 hero portrait: RES.001[86..90] healthy, RES.001[131..135] wounded (< 50% HP)
    uint16_t portBase = (_player.hp * 2 < _player.maxHp) ? 131 : 86;
    if (const D3GR* port = _renderer.getD3GR(makeResId(1, static_cast<uint16_t>(portBase + std::clamp(_player.heroIndex, 0, 4))))) {
        if (port->decodeFrame(0, f) && !f.pixels.empty()) {
            _video.blitFrame(f, 278, 2, 0, 7);
        }
    }

    // Authentic RES.001[25] palette color indices
    static constexpr uint8_t COL_RED   = 130; // hurt flash
    static constexpr uint8_t COL_BLUE  = 105; // NPC marker

    // Authentic gradient HP & SP bar sprites from RES.001[77] frames 3 & 4 (off=(278,36) & (278,40)),
    // clipped horizontally by current/max ratio (exact ANVIL.EXE 0x15e6a..0x15eac!)
    int hpW = (_player.maxHp > 0) ? (_player.hp * 40) / _player.maxHp : 0;
    int spW = (_player.maxSp > 0) ? (_player.sp * 40) / _player.maxSp : 0;
    if (const D3GR* hudGr = _renderer.getD3GR(makeResId(1, 77))) {
        if (hpW > 0 && hudGr->numFrames() > 3 && hudGr->decodeFrame(3, f)) {
            _video.setClip(278, 36, 278 + hpW, 40);
            _video.blitFrame(f, 0, 0, 0, 7);
            _video.resetClip();
        }
        if (spW > 0 && hudGr->numFrames() > 4 && hudGr->decodeFrame(4, f)) {
            _video.setClip(278, 40, 278 + spW, 44);
            _video.blitFrame(f, 0, 0, 0, 7);
            _video.resetClip();
        }
    }

    // Draw equipped weapon icon inside left-hand gold box (278, 45, 18x18) — exact ANVIL.EXE 0x16a48: RES.006[0x0022 + itemId]
    if (showHands && _player.equippedWeapon >= 0) {
        if (const D3GR* wgr = _renderer.getD3GR(makeResId(6, static_cast<uint16_t>(0x0022 + _player.equippedWeapon)))) {
            D3GRFrame wf;
            if (wgr->decodeFrame(0, wf) && !wf.pixels.empty()) {
                _video.setClip(278, 45, 296, 63);
                _video.blitFrame(wf, 278, 45, 0, 7);
                _video.resetClip();
            }
        }
    }

    // Draw active spell crystal orb inside right-hand gold box (299, 45, 19x18) when a spell is selected
    if (showSpells && _player.selectedSpellBookIdx >= 0 && _player.selectedSpellBookIdx < 24 &&
        _player.knownSpells[_player.selectedSpellBookIdx]) {
        if (const D3GR* sgr = _renderer.getD3GR(makeResId(5, RpgTables::SPELL_PREVIEW_RES005[_player.selectedSpellBookIdx]))) {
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
                _video.setClip(299, 45, 318, 63);
                _video.blitFrameScaled(sf, 308 - sw / 2 - ox, 54 - sh / 2 - oy, div, div, 0, 7, palOv);
                _video.resetClip();
            }
        }
    }

    // Exact ANVIL.EXE 0x15e13..0x15e28 & 0x16d62..0x16da4 compass (RES.001[77] frames 6+dir stationary, frame 5 mid-turn)
    if (const D3GR* hudGr = _renderer.getD3GR(makeResId(1, 77))) {
        uint16_t cf = static_cast<uint16_t>(6 + (_player.dir & 3));
        if (_turning && _turnStepIdx == 1) cf = 5;
        if (cf < hudGr->numFrames() && hudGr->decodeFrame(cf, f) && !f.pixels.empty()) {
            _video.blitFrame(f, 0, 0, 0, 7);
        }
    }

    // Exact ANVIL.EXE 0x2aa08 & 0x23dc7 minimap inside bottom-right parchment (6x6 tiles, 7x7 grid clipped to inner parchment!)
    if (showAutomap) {
        const int mapX0 = 281, mapY0 = 165;
        _video.setClip(mapX0 + 1, mapY0 + 1, mapX0 + 36, mapY0 + 32);
        for (int dy = -3; dy <= 3; ++dy) {
            for (int dx = -3; dx <= 3; ++dx) {
                int mx = (_player.x + dx) & aod::MAP_MASK;
                int my = (_player.y + dy) & aod::MAP_MASK;
                if ((_level.flagsAt(mx, my) & 0x01) == 0) continue;
                uint8_t c = _level.cell(mx, my);
                int sx = mapX0 + 15 + dx * 6;
                int sy = mapY0 + 13 + dy * 6;
                bool isFloor = (c == 0xFF || c == 0x02);
                if (isFloor) _video.fillRect(sx, sy, 6, 6, 38);
                uint16_t cur = _level.headAt(mx, my);
                while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
                    const auto& t = _level.things[cur];
                    if (t.type == Thing::TYPE_ARCH || t.type == Thing::TYPE_DOOR) _video.fillRect(sx + 1, sy + 2, 4, 2, 1);
                    else if (t.type == Thing::TYPE_ITEM || t.type == Thing::TYPE_PROP || t.type == Thing::TYPE_CONTAINER) _video.fillRect(sx + 1, sy + 1, 3, 3, 192);
                    else if (t.type == Thing::TYPE_MONSTER && t.state == 0) _video.fillRect(sx + 1, sy + 1, 3, 3, 121);
                    else if (t.type == Thing::TYPE_NPC) _video.fillRect(sx + 1, sy + 1, 3, 3, COL_BLUE);
                    cur = t.next;
                }
            }
        }
        if (const D3GR* sheet = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_INVENTORY_BG))) {
            uint16_t af = static_cast<uint16_t>(26 + (_player.dir & 3));
            if (af < sheet->numFrames() && sheet->decodeFrame(af, f)) {
                _video.blitFrame(f, mapX0 + 15 - f.xOffset, mapY0 + 13 - f.yOffset, 0, 7);
            }
        }
        _video.resetClip();
    }

    if (_toastTimerMs > 0 && !_log.empty()) {
        _video.drawText(_fontSmall, 7, 189, _log.back(), 0);
        _video.drawText(_fontSmall, 6, 188, _log.back(), 7);
    }
    if (_hurtFlashMs > 0) {
        _video.drawRect(0, 0, 320, 200, COL_RED);
        _video.drawRect(1, 1, 318, 198, COL_RED);
    }
}

void Game::renderMiniViewport(int dstX, int dstY, int dstW, int dstH) {
    // Capture a miniature copy of the 3D dungeon view without leaking 24-bit NPC/monster overlays!
    // Uses the level's actual tileset palette for accurate colors (or grayscale for the 42x24 return box).
    uint8_t savedFb[Video::SCREEN_W * Video::SCREEN_H];
    std::memcpy(savedFb, _video.fb(), sizeof(savedFb));
    std::vector<uint32_t> savedRgb;
    bool hadRgb = _video.hasRgbOverlay();
    if (hadRgb) {
        savedRgb.assign(_video.rgbOverlay(), _video.rgbOverlay() + Video::SCREEN_W * Video::SCREEN_H);
    }

    _video.clearRgbOverlay();
    _renderer.renderView(_level, _player.x, _player.y, _player.dir, 0);

    uint8_t viewFb[Video::SCREEN_W * Video::SCREEN_H];
    std::memcpy(viewFb, _video.fb(), sizeof(viewFb));
    std::vector<uint32_t> viewRgb;
    bool viewHasRgb = _video.hasRgbOverlay();
    if (viewHasRgb) {
        viewRgb.assign(_video.rgbOverlay(), _video.rgbOverlay() + Video::SCREEN_W * Video::SCREEN_H);
    }

    // Restore original framebuffer & rgbOverlay
    std::memcpy(_video.fb(), savedFb, sizeof(savedFb));
    _video.clearRgbOverlay();
    if (hadRgb) {
        std::memcpy(_video.rgbOverlay(), savedRgb.data(), savedRgb.size() * sizeof(uint32_t));
        _video.setHasRgbOverlay(true);
    }

    // Build 256-entry RGB palette from the current dungeon tileset (or current video palette as fallback)
    uint8_t pal[256 * 3];
    std::memcpy(pal, _video.palette(), sizeof(pal));
    if (const D3GR* wgr = _renderer.getD3GR(_level.tilesetBaseRes())) {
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
            _video.setRgbPixel(dstX + x, dstY + y, rgba);
        }
    }
}

void Game::renderInventory() {
    // Authentic Character/Inventory Screen (RES.001[62] frame 0 + hero paperdoll RES.001[63..67], matching DOSBox 12_inventory.png!)
    if (const D3GR* uiPal = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_PALETTE_GAME))) {
        if (uiPal->palette().present) _video.setPaletteFromD3GR(*uiPal);
    }
    D3GRFrame f;
    if (const D3GR* sheet = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_INVENTORY_BG))) {
        if (sheet->palette().present) _video.setPaletteFromD3GR(*sheet);
        if (sheet->decodeFrame(0, f)) _video.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
    }
    // Full-body hero paperdoll on left panel (RES.001[63..67], off=(0,51))
    int h = std::clamp(_player.heroIndex, 0, 4);
    if (const D3GR* doll = _renderer.getD3GR(makeResId(1, static_cast<uint16_t>(63 + h)))) {
        if (doll->decodeFrame(0, f)) _video.blitFrame(f, 0, 0, 0, 7);
    }
    // Hero portrait at top-left (6, 6): RES.001[86..90] healthy, RES.001[131..135] wounded
    uint16_t invPortBase = (_player.hp * 2 < _player.maxHp) ? 131 : 86;
    if (const D3GR* port = _renderer.getD3GR(makeResId(1, static_cast<uint16_t>(invPortBase + h)))) {
        if (port->decodeFrame(0, f)) _video.blitFrame(f, 6, 6, 0, 7);
    }
    const std::string& heroNm = _player.name.empty() ? std::string(HERO_NAMES[h]) : _player.name;
    _video.drawText(_fontGold, 82 - _video.measureText(_fontGold, heroNm) / 2, 7, heroNm, 7);
    // Exact ANVIL.EXE 0x23c3f..0x23ccd mouse-tracking purple eye (RES.001[76] frames 0..8 at (54, 20))
    if (const D3GR* eye = _renderer.getD3GR(makeResId(1, 76))) {
        int ec = (_mouseX < 57) ? 0 : ((_mouseX > 76) ? 2 : 1);
        int er = (_mouseY < 29) ? 0 : ((_mouseY > 41) ? 2 : 1);
        uint16_t ef = static_cast<uint16_t>(er * 3 + ec);
        if (ef < eye->numFrames() && eye->decodeFrame(ef, f)) _video.blitFrame(f, 54, 20, 0, 7);
    }
    // Exact RES.001[62] frames 1 & 2 gradient HP & SP bars (off=(7,42) and (7,47), matching DOSBox 12_inventory.png!)
    int hpW = (_player.maxHp > 0) ? (_player.hp * 40) / _player.maxHp : 0;
    int spW = (_player.maxSp > 0) ? (_player.sp * 40) / _player.maxSp : 0;
    if (const D3GR* sheet = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_INVENTORY_BG))) {
        if (hpW > 0 && sheet->numFrames() > 1 && sheet->decodeFrame(1, f)) {
            _video.setClip(7, 42, 7 + hpW, 46);
            _video.blitFrame(f, 0, 0, 0, 7);
            _video.resetClip();
        }
        if (spW > 0 && sheet->numFrames() > 2 && sheet->decodeFrame(2, f)) {
            _video.setClip(7, 47, 7 + spW, 51);
            _video.blitFrame(f, 0, 0, 0, 7);
            _video.resetClip();
        }
    }

    // Draw inventory items cleanly inside the central red grid (x=126..240, y=18..116)
    int col = 0, row = 0;
    D3GRFrame icon;
    for (uint16_t itemId : _player.inventory) {
        int ix = 128 + col * 28;
        int iy = 20 + row * 28;
        if (const D3GR* gr = _renderer.getD3GR(makeResId(6, static_cast<uint16_t>(aod::ITEM_RES_BASE + itemId)))) {
            if (gr->decodeFrame(0, icon) && !icon.pixels.empty()) {
                int32_t div = (icon.width > 22 || icon.height > 22)
                                  ? static_cast<int32_t>((static_cast<int64_t>(std::max(icon.width, icon.height)) << 16) / 22)
                                  : 0x10000;
                int sw = static_cast<int>((static_cast<int64_t>(icon.width) << 16) / div);
                int sh = static_cast<int>((static_cast<int64_t>(icon.height) << 16) / div);
                int ox = static_cast<int>((static_cast<int64_t>(icon.xOffset) << 16) / div);
                int oy = static_cast<int>((static_cast<int64_t>(icon.yOffset) << 16) / div);
                _video.blitFrameScaled(icon, ix + (24 - sw) / 2 - ox, iy + (24 - sh) / 2 - oy, div, div, 0, 7);
            }
        }
        if (++col >= 4) { col = 0; if (++row >= 3) break; }
    }

    // Draw equipped armor & weapon icons on the hero paperdoll (ANVIL.EXE RES.001[204] id=8)
    auto drawPaperdollItem = [&](int16_t itemId, int cx, int cy) {
        if (itemId < 0) return;
        if (const D3GR* gr = _renderer.getD3GR(makeResId(6, static_cast<uint16_t>(aod::ITEM_RES_BASE + itemId)))) {
            D3GRFrame eq;
            if (gr->decodeFrame(0, eq) && !eq.pixels.empty()) {
                int32_t div = (eq.width > 28 || eq.height > 28)
                                  ? static_cast<int32_t>((static_cast<int64_t>(std::max(eq.width, eq.height)) << 16) / 28)
                                  : 0x10000;
                int sw = static_cast<int>((static_cast<int64_t>(eq.width) << 16) / div);
                int sh = static_cast<int>((static_cast<int64_t>(eq.height) << 16) / div);
                int ox = static_cast<int>((static_cast<int64_t>(eq.xOffset) << 16) / div);
                int oy = static_cast<int>((static_cast<int64_t>(eq.yOffset) << 16) / div);
                _video.blitFrameScaled(eq, cx - sw / 2 - ox, cy - sh / 2 - oy, div, div, 0, 7);
            }
        }
    };
    drawPaperdollItem(_player.equippedArmor, 58, 112);
    drawPaperdollItem(_player.equippedWeapon, 88, 134);
    drawPaperdollItem(_player.equippedAmulet, 58, 72);

    // Draw open Container / Pouch contents in right-hand pane (254,33)-(313,112) (ANVIL.EXE RES.001[204] id=7)
    if (_openContainerId >= 0) {
        _video.fillRect(254, 33, 60, 80, 1);
        const auto& cont = _player.containerContents[static_cast<uint16_t>(_openContainerId)];
        for (size_t ci = 0; ci < cont.size() && ci < 6; ++ci) {
            int cx = 256 + static_cast<int>(ci % 2) * 29;
            int cy = 34 + static_cast<int>(ci / 2) * 26;
            if (const D3GR* gr = _renderer.getD3GR(makeResId(6, static_cast<uint16_t>(aod::ITEM_RES_BASE + cont[ci])))) {
                if (gr->decodeFrame(0, icon) && !icon.pixels.empty()) {
                    int32_t div = (icon.width > 22 || icon.height > 22)
                                      ? static_cast<int32_t>((static_cast<int64_t>(std::max(icon.width, icon.height)) << 16) / 22)
                                      : 0x10000;
                    int sw = static_cast<int>((static_cast<int64_t>(icon.width) << 16) / div);
                    int sh = static_cast<int>((static_cast<int64_t>(icon.height) << 16) / div);
                    int ox = static_cast<int>((static_cast<int64_t>(icon.xOffset) << 16) / div);
                    int oy = static_cast<int>((static_cast<int64_t>(icon.yOffset) << 16) / div);
                    _video.blitFrameScaled(icon, cx + (24 - sw) / 2 - ox, cy + (24 - sh) / 2 - oy, div, div, 0, 7);
                }
            }
        }
    }

    // Parchment info/hover bar (x=124..316, y=120, ANVIL.EXE 0x23d1f)
    std::string barTxt;
    if (_mouseX >= 126 && _mouseX < 242 && _mouseY >= 18 && _mouseY < 116) {
        int hc = (_mouseX - 126) / 28;
        int hr = (_mouseY - 18) / 28;
        size_t hIdx = static_cast<size_t>(hr * 4 + hc);
        if (hIdx < _player.inventory.size()) {
            uint16_t hid = _player.inventory[hIdx];
            int wt = (hid < 250) ? RpgTables::ITEM_WEIGHT[hid] : 1;
            barTxt = itemName(hid) + " (" + std::to_string(wt) + " Kg)";
        }
    } else if (_openContainerId >= 0 && _mouseX >= 254 && _mouseX <= 313 && _mouseY >= 33 && _mouseY <= 112) {
        const auto& cont = _player.containerContents[static_cast<uint16_t>(_openContainerId)];
        int hc = std::clamp((_mouseX - 254) / 29, 0, 1);
        int hr = std::clamp((_mouseY - 33) / 26, 0, 2);
        size_t cidx = static_cast<size_t>(hr * 2 + hc);
        if (cidx < cont.size()) {
            uint16_t hid = cont[cidx];
            int wt = (hid < 250) ? RpgTables::ITEM_WEIGHT[hid] : 1;
            barTxt = itemName(hid) + " (" + std::to_string(wt) + " Kg)";
        } else {
            barTxt = itemName(static_cast<uint16_t>(_openContainerId)) + " (" + std::to_string(cont.size()) + "/6)";
        }
    }
    if (barTxt.empty() && _heldItem >= 0) {
        uint16_t hid = static_cast<uint16_t>(_heldItem);
        int wt = (hid < 250) ? RpgTables::ITEM_WEIGHT[hid] : 1;
        barTxt = itemName(hid) + " (" + std::to_string(wt) + " Kg)";
    }
    if (barTxt.empty()) barTxt = _invInfoText;
    if (barTxt.empty()) {
        // Exact ANVIL.EXE 0x23537..0x2361f & obj2.bin @ 0x610b8/0x610d4 exertion warning
        int pen = exertionPenalty();
        if (pen > 0) {
            barTxt = "Weak from exertion: -" + std::to_string(pen) + " Agi, -" + std::to_string(pen) + " Str";
        }
    }
    if (!barTxt.empty()) {
        _video.drawText(_fontSmall, 220 - _video.measureText(_fontSmall, barTxt) / 2, 121, barTxt, 7);
    }

    // Highlight active category tab (RES.001[62] frames 7..11) and draw selected tab panel
    if (const D3GR* sheet = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_INVENTORY_BG))) {
        int hiTab = 7 + std::clamp(_invTab, 0, 4);
        if (hiTab < sheet->numFrames() && sheet->decodeFrame(static_cast<uint16_t>(hiTab), f)) {
            _video.blitFrame(f, 0, 0, 0, 7);
        }
    }
    const D3GR* orbGr = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_LEVELUP_ORB));
    D3GRFrame orbF;
    bool hasOrb = (orbGr && orbGr->decodeFrame(0, orbF));
    auto drawStatPips = [&](int y, const char* lbl, int val) {
        _video.drawText(_fontSmall, 126, y, lbl, 7);
        for (int p = 0; p < std::min(val, 10); ++p) {
            // Exact ANVIL.EXE 0x22955: x = 160 (0xa0) + p * 7 (matching DOSBox 12_inventory.png!)
            if (hasOrb) _video.blitFrame(orbF, 160 + p * 7, y - 1, 0, 7);
            else _video.fillRect(160 + p * 7, y + 1, 6, 6, 60);
        }
    };
    if (_invTab == 0) {
        drawStatPips(156, "Strength", effectiveStrength());
        drawStatPips(166, "Stamina",  effectiveStamina());
        drawStatPips(176, "Agility",  effectiveAgility());
        drawStatPips(186, "Power",    effectivePower());
    } else if (_invTab == 1) {
        drawStatPips(156, "Slashing",  _player.weaponSkills[0]);
        drawStatPips(166, "Ranged",    _player.weaponSkills[1]);
        drawStatPips(176, "Hacking",   _player.weaponSkills[2]);
        drawStatPips(186, "Thrusting", _player.weaponSkills[3]);
    } else if (_invTab == 2) {
        std::string wpn = (_player.equippedWeapon >= 0) ? itemName(static_cast<uint16_t>(_player.equippedWeapon)) : "None";
        std::string arm = (_player.equippedArmor  >= 0) ? itemName(static_cast<uint16_t>(_player.equippedArmor))  : "None";
        _video.drawText(_fontSmall, 126, 154, "AC: " + std::to_string(effectiveAC()), 7);
        _video.drawText(_fontSmall, 126, 166, "Wpn: " + wpn.substr(0, 18), 7);
        _video.drawText(_fontSmall, 126, 178, "Arm: " + arm.substr(0, 18), 7);
    } else if (_invTab == 3) {
        // Exact ANVIL.EXE 0x232e0..0x23510 Active Magics tab (RES.000[0x024A] = "No active magics")
        int y = 154;
        auto addBuffLine = [&](uint32_t ms, const char* lbl) {
            if (ms > 0 && y <= 186) {
                _video.drawText(_fontSmall, 126, y, lbl, 7);
                y += 8;
            }
        };
        addBuffLine(_player.graniteWardMs,  "Granite Ward");
        addBuffLine(_player.fireHavenMs,    "Fire Haven");
        addBuffLine(_player.reflectionsMs,  "Reflections");
        addBuffLine(_player.strengthBuffMs, "Strength (+4)");
        addBuffLine(_player.staminaBuffMs,  "Stamina (+4)");
        addBuffLine(_player.agilityBuffMs,  "Agility (+4)");
        addBuffLine(_player.rageBuffMs,     "Rage of Heroes");
        addBuffLine(_player.shadowCloakMs,  "Cloak of Shadow");
        addBuffLine(_player.soulLinkMs,     "Soul Link");
        if (y == 154) {
            std::string noMag = _res.getString(0x024A);
            _video.drawText(_fontSmall, 126, 162, noMag.empty() ? "No active magics" : noMag, 7);
        }
    } else if (_invTab == 4) {
        char stBuf[48];
        std::snprintf(stBuf, sizeof(stBuf), "HP: %d/%d  SP: %d/%d", _player.hp, _player.maxHp, _player.sp, _player.maxSp);
        _video.drawText(_fontSmall, 126, 158, stBuf, 7);
        _video.drawText(_fontSmall, 126, 172, _player.poisoned ? "You are poisoned" : "No afflictions", 7);
    } else {
        char wtBuf[48];
        std::snprintf(wtBuf, sizeof(wtBuf), "Weight: %d / %d Kg", totalCarryWeight(), effectiveStrength() * 10);
        _video.drawText(_fontSmall, 126, 164, wtBuf, 7);
    }

    // Top-right grayscale dungeon mini-viewport (x=276..317, y=2..26, matching DOSBox 12_inventory.png!)
    renderMiniViewport(276, 2, 42, 24);

    // Exact ANVIL.EXE 0x2aa08 & 0x23dc7 live 6x6 minimap inside bottom-right box (279..317, 164..197, matching DOSBox 12_inventory.png!)
    {
        const int mapX0 = 280, mapY0 = 164;
        _video.setClip(mapX0 + 1, mapY0 + 1, mapX0 + 36, mapY0 + 32);
        for (int dy = -3; dy <= 3; ++dy) {
            for (int dx = -3; dx <= 3; ++dx) {
                int mx = (_player.x + dx) & aod::MAP_MASK;
                int my = (_player.y + dy) & aod::MAP_MASK;
                if ((_level.flagsAt(mx, my) & 0x01) == 0) continue;
                uint8_t c = _level.cell(mx, my);
                int sx = mapX0 + 15 + dx * 6;
                int sy = mapY0 + 13 + dy * 6;
                bool isFloor = (c == 0xFF || c == 0x02);
                if (isFloor) _video.fillRect(sx, sy, 6, 6, 38);
                uint16_t cur = _level.headAt(mx, my);
                while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
                    const auto& t = _level.things[cur];
                    if (t.type == Thing::TYPE_ARCH || t.type == Thing::TYPE_DOOR) _video.fillRect(sx + 1, sy + 2, 4, 2, 1);
                    else if (t.type == Thing::TYPE_ITEM || t.type == Thing::TYPE_PROP || t.type == Thing::TYPE_CONTAINER) _video.fillRect(sx + 1, sy + 1, 3, 3, 192);
                    else if (t.type == Thing::TYPE_MONSTER && t.state == 0) _video.fillRect(sx + 1, sy + 1, 3, 3, 121);
                    else if (t.type == Thing::TYPE_NPC) _video.fillRect(sx + 1, sy + 1, 3, 3, 105);
                    cur = t.next;
                }
            }
        }
        if (const D3GR* sheet = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_INVENTORY_BG))) {
            uint16_t af = static_cast<uint16_t>(26 + (_player.dir & 3));
            if (af < sheet->numFrames() && sheet->decodeFrame(af, f)) {
                _video.blitFrame(f, mapX0 + 15 - f.xOffset, mapY0 + 13 - f.yOffset, 0, 7);
            }
        }
        _video.resetClip();
    }
}

void Game::renderJournal() {
    // Exact ANVIL.EXE 0x31920..0x31aff Journal screen:
    // RES.001[82] full-screen book (f0) + RES.001[3] handwritten font, single page x=57..197, y=28..178, step 10, page# at (190,167)
    if (const D3GR* book = _renderer.getD3GR(makeResId(1, 82))) {
        if (book->palette().present) _video.setPaletteFromD3GR(*book);
        D3GRFrame f;
        if (book->decodeFrame(0, f)) _video.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
    }
    const D3GR& jf = (_fontJournal.numFrames() > 0) ? _fontJournal : _fontSmall;
    int totalPages = static_cast<int>(_player.journal.size());
    if (totalPages > 0) _journalPage = std::clamp(_journalPage, 0, totalPages - 1);
    else _journalPage = 0;

    // Page number at exact ANVIL.EXE 0x31939: x = 190 (0xbe), y = 167 (0xa7)
    _video.drawText(jf, 190, 167, std::to_string(_journalPage + 1), 7);

    std::string text;
    if (totalPages == 0) {
        text = "No journal entries yet.";
    } else {
        text = _res.getString(static_cast<uint16_t>(0x02A7 + _player.journal[_journalPage]));
    }

    // Word-wrap across x = 57 (0x39) .. 197 (0xc5) (140 px wide), y = 28 (0x1c) .. 178 (0xb2), step 10 (0x0a)
    int y = 28;
    std::string line, word;
    auto flushWord = [&]() {
        if (word.empty()) return;
        std::string cand = line.empty() ? word : (line + " " + word);
        if (_video.measureText(jf, cand) > 140 && !line.empty()) {
            if (y < 178) _video.drawText(jf, 57, y, line, 7);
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
            if (!line.empty() && y < 178) _video.drawText(jf, 57, y, line, 7);
            y += 10;
            line.clear();
        } else if (c == ' ') {
            flushWord();
        } else {
            word.push_back(c);
        }
    }
    flushWord();
    if (!line.empty() && y < 178) _video.drawText(jf, 57, y, line, 7);
}

void Game::renderSpellbook() {
    // Exact ANVIL.EXE 0x31e6c..0x320ee Spellbook screen:
    // RES.001[84] tome background, RES.001[222] rune/parchment overlay, RES.001[224] description font (x=57..197, y=28..178)
    D3GRFrame f;
    if (const D3GR* tome = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_SPELLBOOK_BG))) {
        if (tome->palette().present) _video.setPaletteFromD3GR(*tome);
        if (tome->decodeFrame(0, f)) _video.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
    }
    int bIdx = std::clamp(_player.selectedSpellBookIdx, 0, 23);
    int spellId = RpgTables::BOOK_TO_SPELL[bIdx];
    if (const D3GR* rune = _renderer.getD3GR(makeResId(1, 222))) {
        uint16_t rf = static_cast<uint16_t>(bIdx < rune->numFrames() ? bIdx : 0);
        if (rune->decodeFrame(rf, f)) _video.blitFrame(f, 0, 0, 0, 7);
    }
    // Exact ANVIL.EXE 0x31fa8..0x31fe9: gold preview box (RES.001[77] f18) + animated RES.005 spell preview at (288, 1)
    if (const D3GR* hudGr = _renderer.getD3GR(makeResId(1, 77))) {
        if (hudGr->numFrames() > 18 && hudGr->decodeFrame(18, f)) {
            _video.blitFrame(f, 9, -65, 0, 7);
        }
    }
    if (const D3GR* prev = _renderer.getD3GR(makeResId(5, RpgTables::SPELL_PREVIEW_RES005[bIdx]))) {
        uint16_t pf = static_cast<uint16_t>((sysGetTicksMs() / 100) % std::max<uint16_t>(1, prev->numFrames()));
        if (prev->decodeFrame(pf, f) && !f.pixels.empty()) {
            const D3GRPalette* palOv = prev->palette().present ? &prev->palette() : nullptr;
            _video.blitFrameScaled(f, 288, 1, 0x10000, 0x10000, 0, 7, palOv);
        }
    }
    // SP cost at (288, 19) in RES.001[2] (0x31e83..0x31eba)
    char spBuf[24];
    std::snprintf(spBuf, sizeof(spBuf), "SP:%d", RpgTables::SPELL_SP_COST[spellId]);
    _video.drawText(_fontSmall, 286, 19, spBuf, 7);

    // Spell description RES.000[0x28D + bIdx] word-wrapped in x = 57..197, y = 28..178, step 10 (0x31ebf..0x31f64)
    const D3GR& sf = (_fontSpellbook.numFrames() > 0) ? _fontSpellbook : (_fontJournal.numFrames() > 0 ? _fontJournal : _fontSmall);
    std::string desc = _res.getString(static_cast<uint16_t>(0x028D + bIdx));
    int y = 28;
    std::string line, word;
    auto flushW = [&]() {
        if (word.empty()) return;
        std::string cand = line.empty() ? word : (line + " " + word);
        if (_video.measureText(sf, cand) > 140 && !line.empty()) {
            if (y < 178) _video.drawText(sf, 57, y, line, 7);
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
            if (!line.empty() && y < 178) _video.drawText(sf, 57, y, line, 7);
            y += 10;
            line.clear();
        } else if (c == ' ') {
            flushW();
        } else {
            word.push_back(c);
        }
    }
    flushW();
    if (!line.empty() && y < 178) _video.drawText(sf, 57, y, line, 7);
}

void Game::applyOptionsAudio() {
    // Exact RES.001[201] sliders: Volume (0..80), Balance (+40 = Music top, 0 = Center, -40 = Sound FX bottom)
    float master = std::clamp(static_cast<float>(_optVolume) / 80.0f, 0.0f, 1.0f);
    float musRatio = (_optBalance < 0) ? std::clamp((40.0f + static_cast<float>(_optBalance)) / 40.0f, 0.0f, 1.0f) : 1.0f;
    float sfxRatio = (_optBalance > 0) ? std::clamp((40.0f - static_cast<float>(_optBalance)) / 40.0f, 0.0f, 1.0f) : 1.0f;
    _audio.setMusicVolume(master * musRatio);
    _audio.setSfxVolume(master * sfxRatio);
    _audio.setMuted(_optVolume <= 0);
}

void Game::renderOptions() {
    // Exact ANVIL.EXE 0x3b630..0x3ba58 Options screen:
    // RES.001[201] (0x800100c9) full-screen panel (f0) + base overlay (f4) + checkboxes (f1) + sliders (f2) + live mini-viewport & minimap
    _video.clearRgbOverlay();
    D3GRFrame f;
    const D3GR* optGr = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_OPTIONS_BG));
    if (optGr) {
        if (optGr->palette().present) _video.setPaletteFromD3GR(*optGr);
        else applyUiPalette();
        if (optGr->decodeFrame(0, f)) _video.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, aod::SHADE_IDENTITY);
        if (optGr->numFrames() > 4 && optGr->decodeFrame(4, f)) _video.blitFrame(f, 0, 0, 0, aod::SHADE_IDENTITY);
    }

    // Top-right grayscale dungeon mini-viewport (ANVIL.EXE 0x3b640..0x3b71e: x=277 (0x115), y=2)
    renderMiniViewport(277, 2, 42, 24);

    // Bottom-right live 6x6 minimap (ANVIL.EXE 0x3b723..0x3b756: x=280 (0x118), y=163 (0xa3) + RES.001[201] f8..11 arrow)
    {
        const int mapX0 = 280, mapY0 = 163;
        _video.setClip(mapX0 + 1, mapY0 + 1, mapX0 + 36, mapY0 + 32);
        for (int dy = -3; dy <= 3; ++dy) {
            for (int dx = -3; dx <= 3; ++dx) {
                int mx = (_player.x + dx) & aod::MAP_MASK;
                int my = (_player.y + dy) & aod::MAP_MASK;
                if ((_level.flagsAt(mx, my) & 0x01) == 0) continue;
                uint8_t c = _level.cell(mx, my);
                int sx = mapX0 + 15 + dx * 6;
                int sy = mapY0 + 13 + dy * 6;
                bool isFloor = (c == 0xFF || c == 0x02);
                if (isFloor) _video.fillRect(sx, sy, 6, 6, 38);
            }
        }
        if (optGr) {
            uint16_t af = static_cast<uint16_t>(8 + (_player.dir & 3));
            if (af < optGr->numFrames() && optGr->decodeFrame(af, f)) {
                _video.blitFrame(f, mapX0 + 15 - f.xOffset, mapY0 + 15 - f.yOffset, 0, 7);
            }
        }
        _video.resetClip();
    }

    if (optGr) {
        // 7 checkboxes (RES.001[201] frame 1, ANVIL.EXE 0x3b75b..0x3b8a1)
        D3GRFrame chk;
        if (optGr->numFrames() > 1 && optGr->decodeFrame(1, chk)) {
            if (_optFlags & aod::OPT_SHOW_HANDS) _video.blitFrame(chk, 29,  31, 0, 7); // Hands
            if (_optFlags & aod::OPT_SHOW_SPELLS) _video.blitFrame(chk, 29,  45, 0, 7); // Spells
            if (_optFlags & aod::OPT_SHOW_AUTOMAP) _video.blitFrame(chk, 29,  59, 0, 7); // Automap
            if (_optFlags & aod::OPT_ICON_SLIDE) _video.blitFrame(chk, 29,  73, 0, 7); // Icon slide
            if (_optFlags & aod::OPT_VOICES) _video.blitFrame(chk, 155, 171, 0, 7); // Voices
            if (_optFlags & aod::OPT_SUBTITLES) _video.blitFrame(chk, 155, 185, 0, 7); // Subtitles
            // Automap output radio: Printer (0x04 set) at (29, 136) vs Disk (0x04 clear) at (29, 167)
            _video.blitFrame(chk, 29, (_optFlags & aod::OPT_MAP_PRINTER) ? 136 : 167, 0, 7);
        }

        // 3 vertical sliders (RES.001[201] frame 2, ANVIL.EXE 0x3b965..0x3ba34)
        D3GRFrame knob;
        if (optGr->numFrames() > 2 && optGr->decodeFrame(2, knob)) {
            _video.blitFrame(knob, 143, 129 - _optVolume,     0, 7); // Volume (0..80)
            _video.blitFrame(knob, 211,  89 - _optBalance,    0, 7); // Balance (-40..+40)
            _video.blitFrame(knob, 275, 103 - _optBrightness, 0, 7); // Brightness (-40..+40)
        }
    }
}

std::string Game::saveSlotLabel(int slot) {
    char path[64];
    std::snprintf(path, sizeof(path), "saves/save%02d.bin", slot);
    SysFile* f = sysFileOpen(path, SysFileMode::Read);
    if (!f) return "(Empty)";
    uint32_t magic = 0;
    int hIdx = 0, lid = 0;
    bool ok = (readPod(f, magic) && magic == aod::SAVE_MAGIC_V2 &&
               readPod(f, hIdx) && readPod(f, lid));
    sysFileClose(f);
    if (!ok) return "Saved Game";
    int hi = std::clamp(hIdx, 0, 4);
    std::string hname = _res.getString(static_cast<uint16_t>(733 + hi));
    if (hname.empty()) hname = HERO_NAMES[hi];
    std::string lname = _res.getString(static_cast<uint16_t>(508 + (lid % 32) * 2));
    if (lname.empty()) lname = "Level " + std::to_string(lid);
    return hname + " - " + lname;
}

void Game::renderSaveLoad() {
    // Exact ANVIL.EXE 0x3a9b0..0x3ac2f Save/Load screen:
    // RES.001[198] (0x800100c6) background (f0) + slot bars (f1 @ y=row*17) + RES.001[199]/[200] fonts
    _video.clearRgbOverlay();
    D3GRFrame f;
    const D3GR* slGr = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_SAVELOAD_BG));
    if (slGr) {
        if (slGr->palette().present) _video.setPaletteFromD3GR(*slGr);
        else applyUiPalette();
        if (slGr->decodeFrame(0, f)) _video.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, aod::SHADE_IDENTITY);
    }

    // Center preview & top-right mini-viewport when opened from in-game (ANVIL.EXE 0x3ab8f..0x3ac03)
    if (!_saveLoadFromTitle) {
        renderMiniViewport(80, 6, 160, 96);
        renderMiniViewport(277, 2, 42, 24);
    }

    const D3GR& fSel  = (_fontSaveSel.numFrames() > 0) ? _fontSaveSel : _fontGold;
    const D3GR& fNorm = (_fontSaveNormal.numFrames() > 0) ? _fontSaveNormal : _fontWhite;
    for (int row = 0; row < 5; ++row) {
        int slot = _saveScroll + row;
        int yOff = row * 17; // 0x11
        if (slGr && slGr->numFrames() > 1 && slGr->decodeFrame(1, f)) {
            _video.blitFrame(f, 0, yOff, 0, 7);
        }
        std::string numStr = std::to_string(slot + 1);
        int nw = _video.measureText(fSel, numStr);
        _video.drawText(fSel, 48 + (32 - nw) / 2, 114 + yOff, numStr, 7);

        const D3GR& rowFont = (slot == _saveSelected) ? fSel : fNorm;
        std::string lbl = saveSlotLabel(slot);
        _video.setClip(80, 111 + yOff, 314, 128 + yOff);
        _video.drawText(rowFont, 80, 114 + yOff, lbl, 7);
        _video.resetClip();
    }
}

void Game::renderLevelUp() {
    // Authentic ANVIL.EXE 0x3db8c..0x3dd50 Level-Up / Skill Allocation screen:
    // RES.001[31] red-axe panel + RES.001[32] Gold Gothic + RES.001[33] White Gothic + RES.001[34] gold orb pips
    D3GRFrame f;
    if (const D3GR* bg = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_LEVELUP_BG))) {
        if (bg->palette().present) _video.setPaletteFromD3GR(*bg);
        if (bg->decodeFrame(0, f)) _video.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
    }
    const D3GR& fg = (_fontGold.numFrames() > 0) ? _fontGold : _fontLarge;
    const D3GR& fw = (_fontWhite.numFrames() > 0) ? _fontWhite : _fontSmall;
    const D3GR* orbGr = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_LEVELUP_ORB));
    D3GRFrame orbF;
    bool hasOrb = (orbGr && orbGr->decodeFrame(0, orbF));

    std::string title = "Skill Allocation";
    _video.drawText(fg, 160 - _video.measureText(fg, title) / 2, 14, title, 7);
    std::string sub = "Select the skills you wish to improve.";
    _video.drawText(_fontSmall, 160 - _video.measureText(_fontSmall, sub) / 2, 30, sub, 7);
    char poolBuf[32];
    std::snprintf(poolBuf, sizeof(poolBuf), "Pool: %d", _player.skillPoints);
    _video.drawText(fg, 160 - _video.measureText(fg, poolBuf) / 2, 40, poolBuf, 7);

    // Left column: 4 Weapon skills
    for (int i = 0; i < 4; ++i) {
        int y = 58 + i * 22;
        bool sel = (_levelUpCursor == i);
        _video.drawText(sel ? fg : fw, 24, y, SKILL_NAMES[i], 7);
        for (int p = 0; p < std::min<int>(_player.weaponSkills[i], 10); ++p) {
            if (hasOrb) _video.blitFrame(orbF, 98 + p * 7, y + 2, 0, 7);
        }
    }
    // Right column: 7 Magic schools
    for (int i = 0; i < 7; ++i) {
        int y = 58 + i * 15;
        bool sel = (_levelUpCursor == 4 + i);
        _video.drawText(_fontSmall, 168, y + 2, SKILL_NAMES[4 + i], sel ? 10 : 7);
        for (int p = 0; p < std::min<int>(_player.magicSchools[i], 10); ++p) {
            if (hasOrb) _video.blitFrame(orbF, 222 + p * 7, y + 1, 0, 7);
        }
    }
    std::string done = "Done";
    bool hovDone = (_mouseX >= 110 && _mouseX <= 210 && _mouseY >= 168);
    _video.drawText(hovDone ? fg : fw, 160 - _video.measureText(fw, done) / 2, 172, done, 7);
}

void Game::renderOutside() {
    _video.clear(0);
    // Exact ANVIL.EXE 0x2ddc4: full-screen 320x200 RES.002 panorama + shared UI palette (0..143) + authentic HUD!
    if (const D3GR* uiPal = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_PALETTE_GAME))) {
        if (uiPal->palette().present) _video.setPaletteFromD3GR(*uiPal);
    }
    if (_player.outsideNode < static_cast<int>(_anvilDat.outside.size())) {
        const auto& node = _anvilDat.outside[_player.outsideNode];
        int16_t fid = _anvilDat.resolveVal(node.headings[_player.outsideHeading].frameId);
        uint32_t resId = makeResId(2, static_cast<uint16_t>(std::max(0, _player.outsideNode - 1)));
        if (const D3GR* bg = _renderer.getD3GR(resId)) {
            if (bg->palette().present) _video.setPaletteFromD3GR(*bg);
            D3GRFrame f;
            uint16_t fi = static_cast<uint16_t>(std::clamp<int>(fid, 0, std::max(0, static_cast<int>(bg->numFrames()) - 1)));
            if (bg->decodeFrame(fi, f)) _video.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
        }
    }
    renderHud();
}

void Game::advanceDialogueQueue() {
    if (!_dialogueQueue.empty()) {
        DialogueLine line = std::move(_dialogueQueue.front());
        _dialogueQueue.pop_front();
        _dialogueSpeaking = true;
        _dialogueCurrentIsPlayer = line.isPlayer;
        _dialogueLineTimerMs = 0;
        _dialogueLineMinMs = std::max<uint32_t>(1800, static_cast<uint32_t>(line.text.size()) * 55);
        if (line.isPlayer) {
            _dialoguePlayerText = line.text;
            _dialogueNpcText.clear();
        } else {
            _dialogueNpcText = line.text;
            _dialoguePlayerText.clear();
        }
        if (line.voiceIdx >= 0 && line.voiceIdx < 0xFFFF && (_optFlags & aod::OPT_VOICES)) {
            playSpeech(static_cast<uint16_t>(line.voiceIdx));
        }
    } else {
        _dialogueSpeaking = false;
        _dialogueCurrentIsPlayer = false;
        _dialogueNpcText.clear();
        _dialoguePlayerText.clear();
        _dialogueSlidingTopic.clear();
        if (_dialoguePendingExit) {
            _dialoguePendingExit = false;
            _mode = GameMode::Dungeon;
            _renderer.onLevelLoaded(_level);
        }
    }
}

void Game::drawDialogueSubtitle(const D3GR& font, const std::string& text, int baseY) {
    // Exact ANVIL.EXE 0x35d88..0x35ee5 centered subtitle splitter (width 0..274 = 0x112)
    if (text.empty() || font.numFrames() == 0) return;
    int totalW = _video.measureText(font, text);
    auto drawCentered = [&](const std::string& s, int y) {
        int w = _video.measureText(font, s);
        int x = std::max(0, (274 - w) / 2);
        _video.drawText(font, x, y, s, 7);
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
    if (const D3GR* side = _renderer.getD3GR(makeResId(1, 79))) {
        if (side->decodeFrame(0, f)) _video.blitFrame(f, 0, 0, 0, 7);
    }

    // 2. Hero portrait inside top-right gold frame at (278, 2) (ANVIL.EXE 0x35f56..0x35f6d -> 0x15f24):
    //    RES.001[86 + heroIndex], frame 2 when hero is talking (0x36088), frame 0 when idle
    if (const D3GR* port = _renderer.getD3GR(makeResId(1, static_cast<uint16_t>(86 + std::clamp(_player.heroIndex, 0, 4))))) {
        uint16_t pf = (_dialogueSpeaking && _dialogueCurrentIsPlayer && port->numFrames() > 2) ? 2 : 0;
        if (port->decodeFrame(pf, f)) {
            _video.blitFrame(f, 278, 2, 0, 7);
        }
    }

    // 3. Exact ANVIL.EXE 0x35f83..0x35f8f: translucent shade-2 sidebar box at x=277 (0x115), y=37 (0x25), w=42 (0x2a), h=162 (0xa2)
    const uint8_t* darkLut = _video.shadeTable(2);
    uint8_t* fb = _video.fb();
    for (int y = 37; y < 199; ++y) {
        for (int x = 277; x < 319; ++x) fb[y * Video::SCREEN_W + x] = darkLut[fb[y * Video::SCREEN_W + x]];
    }

    // 4. Exact ANVIL.EXE 0x35c7c..0x35d86 Topic list in RES.001[2] (fontSmall_) at x=278 (0x116), y=37 + row*10
    if (_dialogueSpeaking && !_dialogueSlidingTopic.empty()) {
        _video.drawText(_fontSmall, 278, _dialogueSlideY, _dialogueSlidingTopic, 4);
    } else {
        auto topics = _encounterVm.visibleTopics();
        for (size_t i = 0; i < topics.size() && i < 16; ++i) {
            int ty = 37 + static_cast<int>(i) * 10;
            bool hov = (_mouseX >= 276 && _mouseX < 320 && _mouseY >= 36 + static_cast<int>(i) * 10 && _mouseY < 46 + static_cast<int>(i) * 10);
            int shade = 7;
            if (hov) shade = 10;
            else if (topics[i].flags & 0x04) shade = 4;  // asked/visited (0x35d3b)
            else if (topics[i].flags & 0x02) shade = 10; // highlighted (0x35d48)
            _video.drawText(_fontSmall, 278, ty, topics[i].label, shade);
        }
    }

    // 5. Exact ANVIL.EXE 0x35fa8..0x35fde Subtitles (gated on optFlags_ & 0x80, no dark box!):
    //    NPC speech in Blue Gothic (RES.001[1]) at y = vars[0x67] (20)
    //    Player speech in Gold Gothic (RES.001[0]) at y = 178 (0xb2)
    if (_optFlags & aod::OPT_SUBTITLES) {
        if (!_dialogueNpcText.empty()) {
            int npcY = (_anvilDat.vars.size() > 0x67 && _anvilDat.vars[0x67] > 0) ? _anvilDat.vars[0x67] : 20;
            const D3GR& nf = (_fontBlue.numFrames() > 0) ? _fontBlue : _fontSmall;
            drawDialogueSubtitle(nf, _dialogueNpcText, npcY);
        }
        if (!_dialoguePlayerText.empty()) {
            const D3GR& pf = (_fontLarge.numFrames() > 0) ? _fontLarge : _fontSmall;
            drawDialogueSubtitle(pf, _dialoguePlayerText, 178);
        }
    }
}

bool Game::hasAheadOfType(uint8_t thingType, int maxDist) const {
    for (int d = 1; d <= maxDist; ++d) {
        int tx = (_player.x + DIR_DX[_player.dir & 3] * d) & aod::MAP_MASK;
        int ty = (_player.y + DIR_DY[_player.dir & 3] * d) & aod::MAP_MASK;
        uint16_t cur = _level.headAt(tx, ty);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            const auto& t = _level.things[cur];
            if (t.type == thingType) {
                if (thingType == Thing::TYPE_MONSTER && (t.state != 0 || !(t.flags & 0x02))) { cur = t.next; continue; }
                if (thingType == Thing::TYPE_PROP) {
                    // Only interactive props show Open Hand (15): chests (propId 3..7), shrines (0x96), pedestals (0x9E/0x9F), plaques
                    int propId = (resFileNum(t.resId) == 3) ? (static_cast<int>(resIndex(t.resId)) - 0x6D) : -1;
                    bool isChest = (propId >= 3 && propId <= 7);
                    bool isShrineOrPed = (t.resId == makeResId(aod::RES_SPRITES, aod::PROP_SHRINE_ELEM) || t.resId == makeResId(aod::RES_SPRITES, aod::PROP_FOUNTAIN_MANA) || t.resId == makeResId(aod::RES_SPRITES, aod::PROP_FOUNTAIN_HEAL));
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
    if (_mouseX >= 276 && (_mouseY < 72 || _mouseY >= 150)) return 13;
    if (_mouseX < 70) return 10;   // Turn Left arrow
    if (_mouseX >= 250) return 11; // Turn Right arrow
    if (_mouseY >= 176) return 9;  // Walk Backward arrow (bottom strip only, so lower chest is clickable!)
    // Center viewport: inspect cell underfoot (items) and directly ahead (or up to 4 cells for ranged weapons)
    int wpnRange = 1;
    if (_player.equippedWeapon >= 0x08 && _player.equippedWeapon <= 0x1B &&
        RpgTables::WEAPON_SKILL[_player.equippedWeapon - 0x08] == 1) {
        wpnRange = 4;
    }
    if (hasAheadOfType(Thing::TYPE_MONSTER, wpnRange)) return 19; // Red fist (attack!)
    if (hasAheadOfType(Thing::TYPE_NPC, 1)) return 18;     // Speech bubble
    // Check underfoot for dropped/looted items
    {
        uint16_t cur = _level.headAt(_player.x, _player.y);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            if (_level.things[cur].type == Thing::TYPE_ITEM) return 15;
            cur = _level.things[cur].next;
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
    if (_player.outsideNode < 0 || static_cast<size_t>(_player.outsideNode) >= _anvilDat.outside.size()) return false;
    const auto& node = _anvilDat.outside[_player.outsideNode];
    int16_t dest = _anvilDat.resolveVal(node.headings[_player.outsideHeading & 15].destNode);
    return (dest != 0 && dest != 0xFE);
}

int Game::computeOutsideCursor() const {
    // Exact ANVIL.EXE RES.001[209] & RES.001[210] Overworld cursors
    if (_mouseX >= 276 && (_mouseY < 44 || _mouseY >= 150)) return 13;
    if (outsideCanMoveForward()) {
        if (_mouseX < 50) return 10;    // Turn Left
        if (_mouseX >= 248) return 11;  // Turn Right
        return 8;                       // Go Forward (road / dungeon entry!)
    }
    return (_mouseX < 160) ? 10 : 11;   // Turn Left / Turn Right
}

void Game::updateDoorAnimations(uint32_t dtMs) {
    _doorAnimAccumMs += dtMs;
    if (_doorAnimAccumMs < 90) return;
    _doorAnimAccumMs = 0;
    for (int i = 0; i < DungeonLevel::MAX_THINGS; ++i) {
        auto& t = _level.things[i];
        if (t.type == Thing::TYPE_ARCH) {
            if (t.state != 0 && t.frame < 5) t.frame++;
            else if (t.state == 0 && t.frame > 0) t.frame--;
        } else if (t.type == Thing::TYPE_PROP) {
            // Exact ANVIL.EXE 0x1a694..0x1a91e prop & torch animations
            uint32_t rid = t.resId;
            if (rid >= makeResId(aod::RES_SPRITES, aod::PROP_TORCH_FIRST) && rid <= makeResId(aod::RES_SPRITES, aod::PROP_TORCH_LAST)) {
                if (t.frame > 0) t.frame = static_cast<uint8_t>(1 + (std::rand() % 4));
            } else if (rid == makeResId(3, 0x7A) || rid == makeResId(3, 0x99) || rid == makeResId(3, 0xC0)) {
                t.frame = static_cast<uint8_t>((t.frame + 1) % 10);
            } else if (rid == makeResId(3, 0xBE)) {
                // Static held prop
            } else if (rid == makeResId(aod::RES_SPRITES, aod::PROP_FOUNTAIN_MANA)) {
                // Exact ANVIL.EXE 0x1a70e..0x1a7fc: Mana Fountain state machine (0=idle 0..11, 1=partial, 2=full SP restore)
                if (t.state == 0) {
                    t.frame = (t.frame > 11) ? 0 : static_cast<uint8_t>((t.frame + 1) % 12);
                } else if (t.state == 2) {
                    if (t.frame < 11) t.frame++;
                    else {
                        t.frame++;
                        if (t.frame == 20) {
                            _player.sp = _player.maxSp;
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
                            _player.sp = std::min(_player.maxSp, _player.sp + 8 + (std::rand() % 9));
                            logMessage("You regain some mana.");
                        }
                        if (t.frame >= 43) t.state = 0;
                    }
                }
            } else if (rid == makeResId(aod::RES_SPRITES, aod::PROP_FOUNTAIN_HEAL)) {
                // Exact ANVIL.EXE 0x1a7fd..0x1a8b5: Healing Fountain state machine (0=idle, 1=partial, 2=full HP + cure poison)
                if (t.state == 0) {
                    if (t.frame > 0) t.frame = static_cast<uint8_t>(1 + (std::rand() % 4));
                } else if (t.state == 2) {
                    t.frame++;
                    if (t.frame >= 18) {
                        _player.hp = _player.maxHp;
                        _player.poisoned = false;
                        _exertionPoints = 0; // Exact ANVIL.EXE 0x1a859: Healing Fountain clears exertion!
                        t.state = 0;
                        logMessage("Your health is fully restored!");
                    }
                } else if (t.state == 1) {
                    t.frame = (t.frame == 0) ? 19 : static_cast<uint8_t>(t.frame + 1);
                    if (t.frame >= 37) {
                        _player.hp = std::min(_player.maxHp, _player.hp + 10 + (std::rand() % 11));
                        t.state = 0;
                        logMessage("You feel revitalized.");
                    }
                }
            } else if (rid >= makeResId(aod::RES_SPRITES, aod::PROP_CHEST_FIRST) && rid <= makeResId(aod::RES_SPRITES, aod::PROP_CHEST_LAST)) {
                // Exact ANVIL.EXE 0x17c09..0x17c22 & 0x1a8b7: chests animate open ONLY when opened (state != 0)
                if (t.state != 0) {
                    if (const D3GR* gr = _renderer.getD3GR(rid)) {
                        if (t.frame + 1 < gr->numFrames()) t.frame++;
                    }
                }
            } else if (t.frame > 0) {
                // Exact ANVIL.EXE 0x1a8b7..0x1a91e: ALL other props only advance one-shot once triggered (frame > 0)!
                if (const D3GR* gr = _renderer.getD3GR(rid)) {
                    if (t.frame + 1 < gr->numFrames()) {
                        t.frame++;
                    } else if (rid == makeResId(3, 0xB0)) {
                        _level.unlinkThing(i);
                        t.type = Thing::TYPE_FREE;
                    }
                }
            }
        }
    }
}

void Game::renderCursor() {
    // Authentic cursor-held item icon in Inventory mode (ANVIL.EXE RES.001[204])
    if (_mode == GameMode::Inventory && _heldItem >= 0) {
        if (const D3GR* igr = _renderer.getD3GR(makeResId(6, static_cast<uint16_t>(aod::ITEM_RES_BASE + _heldItem)))) {
            D3GRFrame icon;
            if (igr->decodeFrame(0, icon) && !icon.pixels.empty()) {
                int32_t div = (icon.width > 24 || icon.height > 24)
                                  ? static_cast<int32_t>((static_cast<int64_t>(std::max(icon.width, icon.height)) << 16) / 24)
                                  : 0x10000;
                int sw = static_cast<int>((static_cast<int64_t>(icon.width) << 16) / div);
                int sh = static_cast<int>((static_cast<int64_t>(icon.height) << 16) / div);
                int ox = static_cast<int>((static_cast<int64_t>(icon.xOffset) << 16) / div);
                int oy = static_cast<int>((static_cast<int64_t>(icon.yOffset) << 16) / div);
                _video.blitFrameScaled(icon, _mouseX - sw / 2 - ox, _mouseY - sh / 2 - oy, div, div, 0, 7);
                return;
            }
        }
    }

    int curId = 13; // Gold UI pointer (RES.001[13]) by default on menus/inventory/automap
    if (_mode == GameMode::Intro) curId = 16;
    else if (_mode == GameMode::Dungeon) curId = computeDungeonCursor();
    else if (_mode == GameMode::Outside) curId = computeOutsideCursor();

    if (const D3GR* cgr = _renderer.getD3GR(makeResId(1, static_cast<uint16_t>(curId)))) {
        D3GRFrame cf;
        if (cgr->decodeFrame(0, cf) && !cf.pixels.empty()) {
            D3GRHotspot hs = cgr->hotspot(0);
            _video.blitFrame(cf, _mouseX - hs.x, _mouseY - hs.y, 0, 7);
            return;
        }
    }
    if (!_cursorFrame.pixels.empty()) {
        _video.blitFrame(_cursorFrame, _mouseX - _cursorHotspot.x, _mouseY - _cursorHotspot.y, 0, 7);
    }
}

void Game::renderScrollReader() {
    // Exact ANVIL.EXE 0x325b8..0x32ad0 Scroll & Plaque Reader UI:
    // Scroll: RES.001[83] + optional RES.001[223] illustration (frames 0..13), RES.001[5] font, x=26..294, y=26 (or 76), step 10
    // Plaque: RES.001[228], RES.001[227] font, x=54..214, y=30..190, step 10
    uint16_t bgRes = _scrollReaderIsPlaque ? 228 : 83;
    D3GRFrame f;
    if (const D3GR* bg = _renderer.getD3GR(makeResId(1, bgRes))) {
        if (bg->palette().present) _video.setPaletteFromD3GR(*bg);
        if (bg->decodeFrame(0, f)) _video.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
    }
    if (!_scrollReaderIsPlaque && _scrollReaderIllustFrame >= 0) {
        if (const D3GR* ill = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_SCROLL_ILLUST))) {
            uint16_t fr = static_cast<uint16_t>(_scrollReaderIllustFrame);
            if (fr < ill->numFrames() && ill->decodeFrame(fr, f)) {
                _video.blitFrame(f, 0, 0, 0, 7);
            }
        }
    }
    const D3GR& font = _scrollReaderIsPlaque
        ? ((_fontPlaque.numFrames() > 0) ? _fontPlaque : _fontSmall)
        : ((_fontScroll.numFrames() > 0) ? _fontScroll : _fontJournal);
    int startX = _scrollReaderIsPlaque ? 54 : 26;
    int maxX   = _scrollReaderIsPlaque ? 214 : 294;
    int startY = _scrollReaderIsPlaque ? 30 : (_scrollReaderIllustFrame >= 0 ? 76 : 26);
    int maxY   = _scrollReaderIsPlaque ? 190 : 186;

    int cx = startX, cy = startY;
    int spaceW = std::max(3, _video.measureText(font, " "));
    size_t pos = 0;
    while (pos < _scrollReaderText.size() && cy < maxY) {
        while (pos < _scrollReaderText.size() && _scrollReaderText[pos] == ' ') ++pos;
        if (pos >= _scrollReaderText.size()) break;
        size_t end = _scrollReaderText.find(' ', pos);
        if (end == std::string::npos) end = _scrollReaderText.size();
        std::string word = _scrollReaderText.substr(pos, end - pos);
        int ww = _video.measureText(font, word);
        if (cx > startX && cx + ww > maxX) {
            cx = startX;
            cy += 10;
            if (cy >= maxY) break;
        }
        _video.drawText(font, cx, cy, word, 7);
        cx += ww + spaceW;
        pos = end + 1;
    }
}

void Game::render() {
    switch (_mode) {
        case GameMode::Intro:
            _dfa.render(_video, _fontSubtitle.numFrames() > 0 ? &_fontSubtitle : &_fontSmall);
            break;
        case GameMode::TitleMenu:
            renderTitleMenu();
            break;
        case GameMode::HeroSelect:
            renderHeroSelect();
            break;
        case GameMode::Dungeon:
            if (_turning) {
                _renderer.renderTurnView(_level, _player.x, _player.y, _turnPrimaryDir, _turnAltDir, _turnPhases[_turnStepIdx]);
            } else {
                _renderer.renderView(_level, _player.x, _player.y, _player.dir, _stepPhase);
            }
            renderHud();
            renderCursor();
            break;
        case GameMode::Automap:
            if (const D3GR* parch = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_PARCHMENT_BG))) {
                if (parch->palette().present) _video.setPaletteFromD3GR(*parch);
                D3GRFrame f;
                if (parch->decodeFrame(0, f)) _video.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
            }
            _renderer.renderAutomap(_level, _player.x, _player.y, _player.dir, _automapPanX, _automapPanY);
            renderMiniViewport(276, 2, 42, 24);
            // Automap cell text note display / inline editor (press N to annotate current cell)
            {
                uint32_t ck = (static_cast<uint32_t>(_player.levelId & 0x3F) << 12) |
                              (static_cast<uint32_t>(_player.y & aod::MAP_MASK) << 6) |
                              static_cast<uint32_t>(_player.x & aod::MAP_MASK);
                if (_automapEditingNote) {
                    _video.fillRect(8, 184, 234, 12, 1);
                    _video.drawText(_fontSmall, 12, 187, "Note: " + _automapNoteDraft + "_", 7);
                } else {
                    auto nit = _player.mapNotes.find(ck);
                    if (nit != _player.mapNotes.end() && !nit->second.empty()) {
                        _video.fillRect(8, 184, 234, 12, 1);
                        _video.drawText(_fontSmall, 12, 187, "Note: " + nit->second, 7);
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
            _renderer.renderView(_level, _player.x, _player.y, _player.dir, 0);
            renderLevelUp();
            renderCursor();
            break;
        case GameMode::Dialogue:
            _renderer.renderView(_level, _player.x, _player.y, _player.dir, 0);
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
            _video.clear(0);
            D3GRFrame f;
            if (const D3GR* bg = _renderer.getD3GR(makeResId(aod::RES_UI, aod::UI_LEVELUP_BG))) {
                if (bg->decodeFrame(0, f)) _video.blitFrame(f, 0, 0, 0, 7);
            }
            const D3GR& fg = (_fontGold.numFrames() > 0) ? _fontGold : _fontLarge;
            const D3GR& fw = (_fontWhite.numFrames() > 0) ? _fontWhite : _fontSmall;
            std::string t = _loc.tr("gameover.title");
            std::string s1 = "Load Last Save";
            std::string s2 = "Return to Title";
            _video.drawText(fg, 160 - _video.measureText(fg, t) / 2, 54, t, 7);
            _video.drawText(fw, 160 - _video.measureText(fw, s1) / 2, 100, s1, 7);
            _video.drawText(fw, 160 - _video.measureText(fw, s2) / 2, 124, s2, 7);
            renderCursor();
            break;
        }
    }
    _video.present();
}

void Game::run() {
    uint32_t lastTick = sysGetTicksMs();
    while (_running) {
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
