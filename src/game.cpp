#include "game.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

namespace fs = std::filesystem;

static constexpr int DIR_DX[4] = { 0,  1,  0, -1};
static constexpr int DIR_DY[4] = {-1,  0,  1,  0};
static constexpr const char* DIR_NAMES[4] = {"N", "E", "S", "W"};

static constexpr const char* HERO_NAMES[5] = {
    "Tarek", "Branwen", "Tauris", "Kylis", "Nara"
};

bool Game::init(const std::string& dataDir, bool skipIntro, int startLevel) {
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

    // Parse UI fonts and cursor from RES.001
    if (const auto* f = res_.get(1, 2)) fontSmall_.parse(*f);
    if (const auto* f = res_.get(1, 0)) fontLarge_.parse(*f);
    if (const auto* c = res_.get(1, 8)) {
        if (cursorGr_.parse(*c)) {
            cursorGr_.decodeFrame(0, cursorFrame_);
            cursorHotspot_ = cursorGr_.hotspot(0);
        }
    }

    if (!video_.init("Anvil of Dawn (Native SDL2)", 3)) {
        std::fprintf(stderr, "Error: Failed to initialize SDL2 video: %s\n", SDL_GetError());
        return false;
    }
    audio_.init();
    renderer_.init(&res_, &video_);

    // Load master palette (RES.001[25])
    if (const D3GR* pal = renderer_.getD3GR(makeResId(1, 25))) {
        video_.setPaletteFromD3GR(*pal);
    }
    SDL_ShowCursor(SDL_DISABLE);

    running_ = true;

    if (startLevel >= 0) {
        startNewGame(0);
        enterLevel(startLevel);
    } else if (!skipIntro) {
        startIntroSequence();
    } else {
        mode_ = GameMode::TitleMenu;
        playMusic(57); // 0x80080039 main theme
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

    // Verify all 32 levels load cleanly
    int okLevels = 0;
    for (int lid = 0; lid < 32; ++lid) {
        DungeonLevel tmp;
        if (tmp.load(vfs_, lid)) ++okLevels;
    }
    DungeonLevel aod99;
    bool ok99 = aod99.load(vfs_, 99);
    std::printf("  LEVELS.DAT: %d/32 levels loaded, AOD99.LVL=%s\n", okLevels, ok99 ? "OK" : "FAIL");

    // Verify D3GR decoding on tileset 0 wall resource
    DungeonLevel lvl0;
    bool okL0 = lvl0.load(vfs_, 0);
    int okFrames = 0;
    if (okL0) {
        if (const D3GR* w = renderer_.getD3GR(lvl0.tilesetBaseRes())) {
            D3GRFrame fr;
            for (uint16_t i = 0; i < w->numFrames(); ++i) {
                if (w->decodeFrame(i, fr)) ++okFrames;
            }
            std::printf("  D3GR tileset %d wall frames decoded: %d/%u\n", lvl0.tilesetId, okFrames, w->numFrames());
        }
    }

    // Verify DFA decoding on 01CZZ.DFA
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

    // Verify RES.000 string decoding
    std::string s122 = res_.getString(122);
    std::printf("  RES.000[122]: \"%s\"\n", s122.c_str());

    // Render level 0 frame into software framebuffer
    if (okL0) {
        int sx, sy, sd;
        lvl0.findStartCell(sx, sy, sd);
        renderer_.onLevelLoaded(lvl0);
        renderer_.renderView(lvl0, sx, sy, sd, 0);
        int nonZero = 0;
        for (int i = 0; i < Video::SCREEN_W * Video::SCREEN_H; ++i) {
            if (video_.fb()[i] != 0) ++nonZero;
        }
        std::printf("  Dungeon render test (L0 @ %d,%d dir=%d): %d non-zero pixels\n", sx, sy, sd, nonZero);
        if (!dumpDir.empty()) {
            video_.savePpm(dumpDir + "/dungeon_l0.ppm");
            renderTitleMenu();
            video_.savePpm(dumpDir + "/title.ppm");
            renderHeroSelect();
            video_.savePpm(dumpDir + "/heroes.ppm");
        }
    }

    return okLevels == 32 && ok99 && okFrames > 0 && okDfa;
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
    dfaAccumMs_ = 0;
    while (cutsceneIdx_ < cutsceneQueue_.size()) {
        std::string f = cutsceneQueue_[cutsceneIdx_++];
        if (dfa_.open(vfs_, &res_, &audio_, f)) {
            dfa_.stepFrame(video_);
            return;
        }
    }
    // Done with cutscene queue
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

void Game::startNewGame(int heroIdx) {
    player_ = PlayerState{};
    player_.heroIndex = std::clamp(heroIdx, 0, 4);
    player_.name = HERO_NAMES[player_.heroIndex];
    // Distinct starting stats per hero
    static constexpr int BASE_HP[5]  = {110, 95, 120, 85, 90};
    static constexpr int BASE_SP[5]  = { 40, 75,  30, 90, 70};
    static constexpr int BASE_STR[5] = { 16, 12,  18, 10, 13};
    static constexpr int BASE_AGI[5] = { 14, 15,  12, 14, 17};
    player_.maxHp = player_.hp = BASE_HP[player_.heroIndex];
    player_.maxSp = player_.sp = BASE_SP[player_.heroIndex];
    player_.strength = BASE_STR[player_.heroIndex];
    player_.agility  = BASE_AGI[player_.heroIndex];
    player_.inventory = {1, 2, 3}; // Starting sword, healing potion, torch/item

    log_.clear();
    logMessage("Welcome to Anvil of Dawn, " + player_.name + "!");
    logMessage("WASD/Arrows:Move  Space:Attack  E:Use  F:Spell  M:Map  I:Inv");
    enterLevel(0);
}

void Game::enterLevel(int lid, int x, int y, int dir) {
    if (!level_.load(vfs_, lid)) {
        logMessage("Failed to load level " + std::to_string(lid));
        return;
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
    stepPhase_ = 0;
    renderer_.onLevelLoaded(level_);
    mode_ = GameMode::Dungeon;
    playMusic(static_cast<uint16_t>(34 + (lid % 30)));
    logMessage("Entered Dungeon Level " + std::to_string(lid) + " (tileset " + std::to_string(level_.tilesetId) + ")");
}

void Game::playSfx(uint16_t res009Index) {
    if (const auto* pcm = res_.get(9, res009Index)) {
        audio_.playPcm(pcm->data(), pcm->size(), false, 0.9f);
    }
}

void Game::playMusic(uint16_t res008Index) {
    const auto* hmp = res_.get(8, res008Index);
    if (!hmp && res008Index >= 34) hmp = res_.get(8, static_cast<uint16_t>(res008Index - 34));
    if (hmp) audio_.playHmp(hmp->data(), hmp->size(), true);
}

void Game::logMessage(const std::string& msg) {
    log_.push_back(msg);
    while (log_.size() > 4) log_.pop_front();
}

void Game::tryMove(int fwdStep, int rightStep) {
    if (stepping_) return;
    int dx = fwdStep * DIR_DX[player_.dir] + rightStep * DIR_DX[(player_.dir + 1) & 3];
    int dy = fwdStep * DIR_DY[player_.dir] + rightStep * DIR_DY[(player_.dir + 1) & 3];
    int nx = (player_.x + dx) & 63;
    int ny = (player_.y + dy) & 63;

    if (!level_.isWalkable(nx, ny)) {
        // Check if a closed door is blocking -> hint or auto-open?
        uint16_t cur = level_.headAt(nx, ny);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            if (level_.things[cur].type == Thing::TYPE_DOOR && level_.things[cur].state == 0) {
                logMessage("A closed door blocks your path. Press E to open.");
                return;
            }
            if (level_.things[cur].type == Thing::TYPE_MONSTER && level_.things[cur].state == 0) {
                logMessage("A creature blocks your path! Press Space to attack.");
                return;
            }
            cur = level_.things[cur].next;
        }
        return;
    }

    if (fwdStep > 0 && rightStep == 0) {
        stepping_ = true;
        stepPhase_ = 1;
        stepTimerMs_ = 0;
        stepDestX_ = nx;
        stepDestY_ = ny;
    } else {
        player_.x = nx;
        player_.y = ny;
        executeTriggersAt(player_.x, player_.y);
    }
    playSfx(10); // Footstep
}

void Game::turn(int delta) {
    if (stepping_) return;
    player_.dir = (player_.dir + delta) & 3;
}

void Game::interactAhead() {
    int fx = (player_.x + DIR_DX[player_.dir]) & 63;
    int fy = (player_.y + DIR_DY[player_.dir]) & 63;

    // 1. Check items on player's tile or ahead tile
    for (auto [tx, ty] : std::initializer_list<std::pair<int,int>>{{player_.x, player_.y}, {fx, fy}}) {
        uint16_t cur = level_.headAt(tx, ty);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            auto& t = level_.things[cur];
            uint16_t nxt = t.next;
            if (t.type == Thing::TYPE_ITEM) {
                player_.inventory.push_back(t.param);
                level_.unlinkThing(cur);
                t.type = Thing::TYPE_FREE;
                logMessage("Picked up item #" + std::to_string(t.param) + ".");
                playSfx(15);
                return;
            }
            if (t.type == Thing::TYPE_DOOR && tx == fx && ty == fy) {
                t.state = (t.state == 0) ? 1 : 0;
                logMessage(t.state ? "Opened the door." : "Closed the door.");
                playSfx(20);
                return;
            }
            if (t.type == Thing::TYPE_SWITCH && tx == fx && ty == fy) {
                t.state ^= 1;
                logMessage("You pull the switch.");
                playSfx(25);
                return;
            }
            if (t.type == Thing::TYPE_NPC && tx == fx && ty == fy) {
                activeEncounter_ = std::min<int>(t.param, static_cast<int>(anvilDat_.encounters.size()) - 1);
                if (activeEncounter_ >= 0) {
                    uint16_t strIdx = resIndex(anvilDat_.encounters[activeEncounter_].textResId);
                    dialogueText_ = res_.getString(strIdx);
                    if (dialogueText_.empty()) dialogueText_ = "Greetings, traveler. Seek the Anvil of Dawn!";
                    mode_ = GameMode::Dialogue;
                    return;
                }
            }
            if (t.type == Thing::TYPE_STAIRS && tx == fx && ty == fy) {
                int nextLvl = (player_.levelId + 1) % 32;
                logMessage("You take the stairs...");
                enterLevel(nextLvl);
                return;
            }
            if (t.type == Thing::TYPE_CONTAINER && tx == fx && ty == fy) {
                if (t.state == 0) {
                    t.state = 1;
                    uint16_t loot = static_cast<uint16_t>(1 + (t.param % 20));
                    player_.inventory.push_back(loot);
                    logMessage("Opened chest and found item #" + std::to_string(loot) + "!");
                    playSfx(15);
                } else {
                    logMessage("This chest is empty.");
                }
                return;
            }
            cur = nxt;
        }
    }
    logMessage("Nothing happens here.");
}

void Game::meleeAttack() {
    attackFlashMs_ = 160;
    playSfx(30); // Swing

    int fx = (player_.x + DIR_DX[player_.dir]) & 63;
    int fy = (player_.y + DIR_DY[player_.dir]) & 63;
    uint16_t cur = level_.headAt(fx, fy);
    while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
        auto& t = level_.things[cur];
        if (t.type == Thing::TYPE_MONSTER && t.state == 0 && t.param < level_.monsters.size()) {
            auto& m = level_.monsters[t.param];
            int roll = (std::rand() % 20) + 1 + player_.agility / 4;
            if (roll >= 8) {
                int dmg = std::max(1, (std::rand() % 10) + 3 + player_.strength / 3 + player_.weaponLevel * 2);
                m.hp -= dmg;
                player_.weaponXp += dmg;
                if (player_.weaponXp >= player_.weaponLevel * 50) {
                    player_.weaponLevel++;
                    logMessage("Weapons level gained! Now level " + std::to_string(player_.weaponLevel));
                }
                if (m.hp <= 0) {
                    m.active = false;
                    t.state = 1; // dead
                    logMessage("You hit for " + std::to_string(dmg) + " pts. Creature slain!");
                    // Drop monster loot onto cell
                    for (uint16_t itemId : m.lootItems) {
                        int idx = level_.allocThing();
                        if (idx >= 0) {
                            level_.things[idx].type = Thing::TYPE_ITEM;
                            level_.things[idx].param = itemId;
                            level_.things[idx].resId = makeResId(6, static_cast<uint16_t>(0x011D + itemId));
                            level_.linkThing(idx, fx, fy);
                        }
                    }
                    playSfx(35);
                } else {
                    logMessage("You hit for " + std::to_string(dmg) + " pts. Creature has " + std::to_string(m.hp) + " HP.");
                    playSfx(32);
                }
            } else {
                logMessage("Your attack misses.");
            }
            return;
        }
        cur = t.next;
    }
}

void Game::castSpell() {
    static constexpr int SPELL_COST[3] = {10, 12, 18};
    static constexpr const char* SPELL_NAME[3] = {"Heal", "Firebolt", "Lightning"};
    int cost = SPELL_COST[player_.selectedSpell];
    if (player_.sp < cost) {
        logMessage("You are out of spell energy.");
        return;
    }
    player_.sp -= cost;
    player_.magicXp += cost;
    playSfx(40);

    if (player_.selectedSpell == 0) { // Heal
        int heal = 18 + player_.power + player_.magicLevel * 5;
        player_.hp = std::min(player_.maxHp, player_.hp + heal);
        player_.poisoned = false;
        logMessage("Cast Heal: restored " + std::to_string(heal) + " HP.");
        return;
    }

    // Offensive ray up to 3 tiles ahead
    int dmg = (player_.selectedSpell == 1 ? 18 : 28) + player_.power + player_.magicLevel * 4;
    for (int dist = 1; dist <= 3; ++dist) {
        int tx = (player_.x + dist * DIR_DX[player_.dir]) & 63;
        int ty = (player_.y + dist * DIR_DY[player_.dir]) & 63;
        uint8_t c = level_.cell(tx, ty);
        if (c != 0xFF && c != 0x02) break;
        uint16_t cur = level_.headAt(tx, ty);
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            auto& t = level_.things[cur];
            if (t.type == Thing::TYPE_MONSTER && t.state == 0 && t.param < level_.monsters.size()) {
                auto& m = level_.monsters[t.param];
                m.hp -= dmg;
                if (m.hp <= 0) {
                    m.active = false;
                    t.state = 1;
                    logMessage(std::string(SPELL_NAME[player_.selectedSpell]) + " hits for " + std::to_string(dmg) + " — slain!");
                } else {
                    logMessage(std::string(SPELL_NAME[player_.selectedSpell]) + " hits for " + std::to_string(dmg) + " (" + std::to_string(m.hp) + " HP left).");
                }
                return;
            }
            cur = t.next;
        }
    }
    logMessage(std::string("Cast ") + SPELL_NAME[player_.selectedSpell] + " into empty space.");
}

void Game::executeTriggersAt(int x, int y) {
    uint16_t cur = level_.headAt(x, y);
    while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
        const auto& t = level_.things[cur];
        if (t.type == Thing::TYPE_TELEPORTER && t.param < level_.teleporters.size()) {
            const auto& td = level_.teleporters[t.param];
            logMessage("You step into a teleporter!");
            playSfx(45);
            if (td.destLevel != player_.levelId && td.destLevel < 32) {
                enterLevel(td.destLevel, td.destX, td.destY, td.destFacing);
            } else {
                player_.x = td.destX & 63;
                player_.y = td.destY & 63;
                player_.dir = td.destFacing & 3;
            }
            return;
        }
        if (t.type == Thing::TYPE_SPINNER) {
            player_.dir = (player_.dir + 1) & 3;
        }
        if (t.type == Thing::TYPE_HAZARD) {
            player_.hp = std::max(0, player_.hp - 5);
            hurtFlashMs_ = 150;
            logMessage("You take 5 damage from a floor hazard!");
        }
        cur = t.next;
    }
}

void Game::updateMonsters(uint32_t nowMs) {
    for (auto& m : level_.monsters) {
        if (!m.active || m.isNpc || m.thingIdx >= DungeonLevel::MAX_THINGS) continue;
        auto& t = level_.things[m.thingIdx];
        if (t.state != 0) continue;

        int dx = player_.x - t.x;
        int dy = player_.y - t.y;
        int dist = std::abs(dx) + std::abs(dy);

        // Animate idle/walk frame
        if (nowMs - m.lastMoveMs > 350) {
            t.frame = static_cast<uint8_t>((t.frame + 1) & 7);
        }

        if (dist == 1) {
            // Adjacent: attack player every 1.6s
            if (nowMs - m.lastAttackMs > 1600) {
                m.lastAttackMs = nowMs;
                int dmg = std::max(1, (std::rand() % m.attackDmg) + 2);
                player_.hp -= dmg;
                hurtFlashMs_ = 180;
                logMessage("A monster hits you for " + std::to_string(dmg) + " damage!");
                playSfx(33);
                if (player_.hp <= 0) {
                    player_.hp = 0;
                    mode_ = GameMode::GameOver;
                    logMessage("You have fallen in battle.");
                    return;
                }
            }
        } else if (dist > 1 && dist <= 6 && nowMs - m.lastMoveMs > 1100) {
            // Step toward player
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
                level_.moveThing(m.thingIdx, nx, ny);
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
    uint32_t magic = 0x414F4453u; // "AODS"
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
    std::fwrite(&player_.weaponXp, sizeof(int), 1, f);
    std::fwrite(&player_.magicXp, sizeof(int), 1, f);
    uint32_t invCnt = static_cast<uint32_t>(player_.inventory.size());
    std::fwrite(&invCnt, 4, 1, f);
    if (invCnt > 0) std::fwrite(player_.inventory.data(), sizeof(uint16_t), invCnt, f);
    std::fclose(f);
    logMessage("Saved game to slot " + std::to_string(slot) + ".");
    return true;
}

bool Game::loadGame(int slot) {
    char path[64];
    std::snprintf(path, sizeof(path), "saves/save%02d.bin", slot);
    FILE* f = std::fopen(path, "rb");
    if (!f) {
        logMessage("No save in slot " + std::to_string(slot) + ".");
        return false;
    }
    uint32_t magic = 0;
    std::fread(&magic, 4, 1, f);
    if (magic != 0x414F4453u) { std::fclose(f); return false; }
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
    std::fread(&player_.weaponXp, sizeof(int), 1, f);
    std::fread(&player_.magicXp, sizeof(int), 1, f);
    uint32_t invCnt = 0;
    std::fread(&invCnt, 4, 1, f);
    player_.inventory.resize(std::min<uint32_t>(invCnt, 256));
    if (!player_.inventory.empty()) std::fread(player_.inventory.data(), sizeof(uint16_t), player_.inventory.size(), f);
    std::fclose(f);
    player_.name = HERO_NAMES[std::clamp(player_.heroIndex, 0, 4)];
    enterLevel(lid, px, py, pdir);
    logMessage("Loaded save from slot " + std::to_string(slot) + ".");
    return true;
}

void Game::handleEvents() {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT) {
            running_ = false;
            return;
        }
        if (ev.type == SDL_MOUSEMOTION) {
            video_.windowToVirtual(ev.motion.x, ev.motion.y, mouseX_, mouseY_);
        }
        if (ev.type == SDL_KEYDOWN) {
            SDL_Keycode k = ev.key.keysym.sym;
            if (k == SDLK_F11 || (k == SDLK_RETURN && (ev.key.keysym.mod & KMOD_ALT))) {
                video_.toggleFullscreen();
                continue;
            }
            if (k == SDLK_n && (ev.key.keysym.mod & KMOD_CTRL)) {
                audio_.setMuted(!audio_.isMuted());
                continue;
            }

            if (mode_ == GameMode::Intro) {
                if (k == SDLK_ESCAPE) {
                    cutsceneIdx_ = cutsceneQueue_.size();
                    advanceCutscene();
                } else if (k == SDLK_SPACE || k == SDLK_RETURN) {
                    advanceCutscene();
                }
                continue;
            }

            if (mode_ == GameMode::TitleMenu) {
                if (k == SDLK_UP || k == SDLK_w) titleSelection_ = (titleSelection_ + 3) % 4;
                else if (k == SDLK_DOWN || k == SDLK_s) titleSelection_ = (titleSelection_ + 1) % 4;
                else if (k == SDLK_RETURN || k == SDLK_SPACE) {
                    if (titleSelection_ == 0) mode_ = GameMode::HeroSelect;
                    else if (titleSelection_ == 1) { if (!loadGame(0)) mode_ = GameMode::HeroSelect; }
                    else if (titleSelection_ == 2) startIntroSequence();
                    else running_ = false;
                } else if (k == SDLK_ESCAPE) {
                    running_ = false;
                }
                continue;
            }

            if (mode_ == GameMode::HeroSelect) {
                if (k == SDLK_LEFT || k == SDLK_a) heroHover_ = (heroHover_ + 4) % 5;
                else if (k == SDLK_RIGHT || k == SDLK_d) heroHover_ = (heroHover_ + 1) % 5;
                else if (k == SDLK_RETURN || k == SDLK_SPACE) startNewGame(heroHover_);
                else if (k == SDLK_ESCAPE) mode_ = GameMode::TitleMenu;
                continue;
            }

            if (mode_ == GameMode::Automap) {
                if (k == SDLK_m || k == SDLK_TAB || k == SDLK_ESCAPE) mode_ = GameMode::Dungeon;
                continue;
            }
            if (mode_ == GameMode::Inventory) {
                if (k == SDLK_i || k == SDLK_ESCAPE) mode_ = GameMode::Dungeon;
                else if (k == SDLK_u && !player_.inventory.empty()) {
                    player_.hp = std::min(player_.maxHp, player_.hp + 25);
                    player_.inventory.pop_back();
                    logMessage("Used item: restored 25 HP.");
                }
                continue;
            }
            if (mode_ == GameMode::Dialogue) {
                if (k == SDLK_ESCAPE || k == SDLK_SPACE || k == SDLK_RETURN) mode_ = GameMode::Dungeon;
                continue;
            }
            if (mode_ == GameMode::Outside) {
                if (k == SDLK_o || k == SDLK_ESCAPE) {
                    mode_ = GameMode::Dungeon;
                    renderer_.onLevelLoaded(level_);
                } else if (k == SDLK_LEFT || k == SDLK_a) {
                    player_.outsideHeading = (player_.outsideHeading + 15) & 15;
                } else if (k == SDLK_RIGHT || k == SDLK_d) {
                    player_.outsideHeading = (player_.outsideHeading + 1) & 15;
                } else if (k == SDLK_UP || k == SDLK_w || k == SDLK_RETURN) {
                    if (player_.outsideNode < static_cast<int>(anvilDat_.outside.size())) {
                        const auto& node = anvilDat_.outside[player_.outsideNode];
                        int16_t dest = anvilDat_.resolveVal(node.headings[player_.outsideHeading].destNode);
                        if (dest == 0xFF) {
                            enterLevel(node.enterLevel, node.enterX, node.enterY, node.enterFacing);
                        } else if (dest > 0 && dest < static_cast<int>(anvilDat_.outside.size()) && dest != 0xFE) {
                            player_.outsideNode = dest;
                        }
                    }
                }
                continue;
            }
            if (mode_ == GameMode::GameOver) {
                if (k == SDLK_RETURN || k == SDLK_SPACE || k == SDLK_ESCAPE) mode_ = GameMode::TitleMenu;
                continue;
            }

            // Dungeon controls
            switch (k) {
                case SDLK_w: case SDLK_UP:    tryMove(1, 0); break;
                case SDLK_s: case SDLK_DOWN:  tryMove(-1, 0); break;
                case SDLK_a: case SDLK_LEFT:  turn(-1); break;
                case SDLK_d: case SDLK_RIGHT: turn(1); break;
                case SDLK_q:                  tryMove(0, -1); break;
                case SDLK_e:                  interactAhead(); break;
                case SDLK_SPACE:              meleeAttack(); break;
                case SDLK_f:                  castSpell(); break;
                case SDLK_1: player_.selectedSpell = 0; logMessage("Selected spell: Heal (10 SP)"); break;
                case SDLK_2: player_.selectedSpell = 1; logMessage("Selected spell: Firebolt (12 SP)"); break;
                case SDLK_3: player_.selectedSpell = 2; logMessage("Selected spell: Lightning (18 SP)"); break;
                case SDLK_m: case SDLK_TAB:   mode_ = GameMode::Automap; break;
                case SDLK_i:                  mode_ = GameMode::Inventory; break;
                case SDLK_o:                  if (!anvilDat_.outside.empty()) mode_ = GameMode::Outside; break;
                case SDLK_LEFTBRACKET:        enterLevel((player_.levelId + 31) % 32); break;
                case SDLK_RIGHTBRACKET:       enterLevel((player_.levelId + 1) % 32); break;
                case SDLK_F5:                 saveGame(0); break;
                case SDLK_F9:                 loadGame(0); break;
                case SDLK_ESCAPE:             mode_ = GameMode::TitleMenu; playMusic(57); break;
                default: break;
            }
        }

        if (ev.type == SDL_MOUSEBUTTONDOWN) {
            if (mode_ == GameMode::Intro) {
                advanceCutscene();
            } else if (mode_ == GameMode::TitleMenu) {
                // Clickable menu buttons (y = 115, 130, 145, 160)
                if (mouseY_ >= 112 && mouseY_ < 172 && mouseX_ >= 90 && mouseX_ <= 230) {
                    int idx = (mouseY_ - 112) / 15;
                    if (idx == 0) mode_ = GameMode::HeroSelect;
                    else if (idx == 1) { if (!loadGame(0)) mode_ = GameMode::HeroSelect; }
                    else if (idx == 2) startIntroSequence();
                    else if (idx == 3) running_ = false;
                }
            } else if (mode_ == GameMode::HeroSelect) {
                int idx = std::clamp(mouseX_ / 64, 0, 4);
                startNewGame(idx);
            } else if (mode_ == GameMode::Dungeon) {
                if (ev.button.button == SDL_BUTTON_LEFT) {
                    if (mouseY_ < 154) meleeAttack();
                    else if (mouseX_ < 80) mode_ = GameMode::Automap;
                    else if (mouseX_ < 160) mode_ = GameMode::Inventory;
                    else interactAhead();
                } else if (ev.button.button == SDL_BUTTON_RIGHT) {
                    castSpell();
                }
            } else if (mode_ == GameMode::Dialogue || mode_ == GameMode::Automap || mode_ == GameMode::Inventory) {
                mode_ = GameMode::Dungeon;
            }
        }
    }
}

void Game::update(uint32_t dtMs) {
    uint32_t now = SDL_GetTicks();

    if (attackFlashMs_ > 0) attackFlashMs_ = (dtMs >= attackFlashMs_) ? 0 : (attackFlashMs_ - dtMs);
    if (hurtFlashMs_ > 0)   hurtFlashMs_   = (dtMs >= hurtFlashMs_)   ? 0 : (hurtFlashMs_ - dtMs);

    if (mode_ == GameMode::Intro) {
        if (dfa_.isOpen()) {
            dfaAccumMs_ += dtMs;
            if (dfaAccumMs_ >= dfa_.frameDelayMs()) {
                dfaAccumMs_ -= dfa_.frameDelayMs();
                if (!dfa_.stepFrame(video_)) {
                    advanceCutscene();
                }
            }
        } else {
            advanceCutscene();
        }
        return;
    }

    if (mode_ == GameMode::Dungeon) {
        // Smooth 4-phase forward step transition
        if (stepping_) {
            stepTimerMs_ += dtMs;
            if (stepTimerMs_ >= 40) {
                stepTimerMs_ = 0;
                stepPhase_++;
                if (stepPhase_ > 3) {
                    stepping_ = false;
                    stepPhase_ = 0;
                    player_.x = stepDestX_;
                    player_.y = stepDestY_;
                    executeTriggersAt(player_.x, player_.y);
                }
            }
        }

        // Slow passive SP regeneration
        static uint32_t regenAccum = 0;
        regenAccum += dtMs;
        if (regenAccum >= 2500) {
            regenAccum = 0;
            if (player_.sp < player_.maxSp) player_.sp++;
        }

        updateMonsters(now);
    }
}

void Game::renderTitleMenu() {
    video_.clear(0);
    // Draw authentic Anvil of Dawn title screen (RES.001[228] or RES.001[83])
    const D3GR* titleGr = renderer_.getD3GR(makeResId(1, 228));
    if (!titleGr) titleGr = renderer_.getD3GR(makeResId(1, 83));
    if (titleGr) {
        if (titleGr->palette().present) video_.setPaletteFromD3GR(*titleGr);
        D3GRFrame f;
        if (titleGr->decodeFrame(0, f)) {
            video_.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
        }
    }

    // Menu panel overlay
    video_.fillRect(92, 108, 136, 70, 1);
    video_.drawRect(92, 108, 136, 70, 14);
    static constexpr const char* ITEMS[4] = {
        "New Adventure", "Load Saved Game", "Watch Intro", "Quit to OS"
    };
    for (int i = 0; i < 4; ++i) {
        int y = 115 + i * 15;
        if (i == titleSelection_) {
            video_.fillRect(96, y - 2, 128, 12, 4);
        }
        int tw = video_.measureText(fontSmall_, ITEMS[i]);
        video_.drawText(fontSmall_, 160 - tw / 2, y, ITEMS[i], 7);
    }
    renderCursor();
}

void Game::renderHeroSelect() {
    video_.clear(0);
    // Draw the 5 original animated hero portraits from RES.001[191..195]
    for (int i = 0; i < 5; ++i) {
        if (const D3GR* h = renderer_.getD3GR(makeResId(1, static_cast<uint16_t>(191 + i)))) {
            if (i == 0 && h->palette().present) video_.setPaletteFromD3GR(*h);
            D3GRFrame f;
            uint16_t fi = (i == heroHover_) ? static_cast<uint16_t>((SDL_GetTicks() / 150) % std::max<uint16_t>(1, h->numFrames())) : 0;
            if (h->decodeFrame(fi, f)) {
                video_.blitFrame(f, 0, 0, 0, (i == heroHover_) ? 7 : 4);
            }
        }
    }

    video_.fillRect(0, 168, 320, 32, 1);
    video_.drawRect(0, 168, 320, 32, 14);
    std::string prompt = "Choose Your Champion: " + std::string(HERO_NAMES[heroHover_]) + " (Enter / Click)";
    int tw = video_.measureText(fontSmall_, prompt);
    video_.drawText(fontSmall_, 160 - tw / 2, 178, prompt, 7);
    renderCursor();
}

void Game::renderHud() {
    // Bottom HUD bar (y = 154..200)
    video_.fillRect(0, 154, 320, 46, 1);
    video_.drawRect(0, 154, 320, 46, 8);

    // HP & SP bars
    int hpW = (player_.maxHp > 0) ? (player_.hp * 68) / player_.maxHp : 0;
    int spW = (player_.maxSp > 0) ? (player_.sp * 68) / player_.maxSp : 0;
    video_.fillRect(6, 158, 70, 7, 0);
    video_.fillRect(7, 159, hpW, 5, 12); // red
    video_.fillRect(6, 168, 70, 7, 0);
    video_.fillRect(7, 169, spW, 5, 9);  // blue

    char statBuf[64];
    std::snprintf(statBuf, sizeof(statBuf), "HP %d/%d  SP %d/%d", player_.hp, player_.maxHp, player_.sp, player_.maxSp);
    video_.drawText(fontSmall_, 82, 158, statBuf, 7);

    char locBuf[64];
    std::snprintf(locBuf, sizeof(locBuf), "L%02d (%d,%d) %s", player_.levelId, player_.x, player_.y, DIR_NAMES[player_.dir & 3]);
    video_.drawText(fontSmall_, 236, 158, locBuf, 7);

    // Recent combat/status log lines
    int ly = 169;
    size_t start = (log_.size() > 3) ? (log_.size() - 3) : 0;
    for (size_t i = start; i < log_.size(); ++i) {
        video_.drawText(fontSmall_, 82, ly, log_[i], 7);
        ly += 10;
    }

    // Visual attack/hurt feedback
    if (attackFlashMs_ > 0) {
        video_.drawRect(140, 70, 40, 40, 14);
    }
    if (hurtFlashMs_ > 0) {
        video_.drawRect(0, 0, 320, 154, 12);
        video_.drawRect(1, 1, 318, 152, 12);
    }
}

void Game::renderInventory() {
    video_.fillRect(30, 16, 260, 134, 1);
    video_.drawRect(30, 16, 260, 134, 14);
    video_.drawText(fontSmall_, 40, 22, player_.name + " - Character & Inventory (I/Esc to close)", 7);

    char buf[96];
    std::snprintf(buf, sizeof(buf), "STR:%d  AGI:%d  STA:%d  PWR:%d  WpnLv:%d  MagLv:%d",
                  player_.strength, player_.agility, player_.stamina, player_.power,
                  player_.weaponLevel, player_.magicLevel);
    video_.drawText(fontSmall_, 40, 36, buf, 7);

    // Draw item icons from RES.006
    int col = 0, row = 0;
    D3GRFrame icon;
    for (uint16_t itemId : player_.inventory) {
        int ix = 40 + col * 28;
        int iy = 54 + row * 28;
        video_.drawRect(ix, iy, 24, 24, 8);
        if (const D3GR* gr = renderer_.getD3GR(makeResId(6, static_cast<uint16_t>(0x011D + itemId)))) {
            if (gr->decodeFrame(0, icon)) {
                video_.blitFrame(icon, ix + 2, iy + 2, 0, 7);
            }
        }
        if (++col >= 8) { col = 0; if (++row >= 3) break; }
    }
    video_.drawText(fontSmall_, 40, 136, "Press U to use last item (+25 HP)", 7);
}

void Game::renderOutside() {
    video_.clear(0);
    if (player_.outsideNode < static_cast<int>(anvilDat_.outside.size())) {
        const auto& node = anvilDat_.outside[player_.outsideNode];
        int16_t fid = anvilDat_.resolveVal(node.headings[player_.outsideHeading].frameId);
        uint32_t resId = makeResId(2, static_cast<uint16_t>(std::max(0, player_.outsideNode - 1)));
        if (const D3GR* bg = renderer_.getD3GR(resId)) {
            if (bg->palette().present) video_.setPaletteFromD3GR(*bg);
            D3GRFrame f;
            uint16_t fi = static_cast<uint16_t>(std::clamp<int>(fid, 0, std::max(0, static_cast<int>(bg->numFrames()) - 1)));
            if (bg->decodeFrame(fi, f)) {
                video_.blitFrame(f, 0, 0, Video::BLIT_OPAQUE, 7);
            }
        }
        char buf[96];
        int16_t dest = anvilDat_.resolveVal(node.headings[player_.outsideHeading].destNode);
        std::snprintf(buf, sizeof(buf), "Overworld Node %d  Heading %d/15  Dest:%d (Enter:Go, O:Dungeon)",
                      player_.outsideNode, player_.outsideHeading, dest);
        video_.fillRect(0, 184, 320, 16, 1);
        video_.drawText(fontSmall_, 6, 188, buf, 7);
    }
}

void Game::renderDialogue() {
    video_.fillRect(20, 28, 280, 118, 1);
    video_.drawRect(20, 28, 280, 118, 14);
    video_.drawText(fontSmall_, 28, 34, "Encounter (Space/Esc to close):", 7);

    // Simple word-wrap on '@' or 42 chars
    int y = 50;
    std::string cur;
    for (char c : dialogueText_) {
        if (c == '@' || cur.size() >= 42) {
            video_.drawText(fontSmall_, 28, y, cur, 7);
            cur.clear();
            y += 11;
            if (y > 132) break;
            if (c == '@') continue;
        }
        cur.push_back(c);
    }
    if (!cur.empty() && y <= 132) video_.drawText(fontSmall_, 28, y, cur, 7);
}

void Game::renderCursor() {
    if (!cursorFrame_.pixels.empty()) {
        video_.blitFrame(cursorFrame_, mouseX_ - cursorHotspot_.x, mouseY_ - cursorHotspot_.y, 0, 7);
    }
}

void Game::render() {
    switch (mode_) {
        case GameMode::Intro:
            dfa_.render(video_, &fontSmall_);
            break;
        case GameMode::TitleMenu:
            renderTitleMenu();
            break;
        case GameMode::HeroSelect:
            renderHeroSelect();
            break;
        case GameMode::Dungeon:
            video_.setClip(0, 0, Video::SCREEN_W, 154);
            renderer_.renderView(level_, player_.x, player_.y, player_.dir, stepPhase_);
            video_.resetClip();
            renderHud();
            renderCursor();
            break;
        case GameMode::Automap:
            video_.setClip(0, 0, Video::SCREEN_W, 154);
            renderer_.renderView(level_, player_.x, player_.y, player_.dir, 0);
            video_.resetClip();
            renderer_.renderAutomap(level_, player_.x, player_.y, player_.dir);
            renderHud();
            renderCursor();
            break;
        case GameMode::Inventory:
            video_.setClip(0, 0, Video::SCREEN_W, 154);
            renderer_.renderView(level_, player_.x, player_.y, player_.dir, 0);
            video_.resetClip();
            renderInventory();
            renderHud();
            renderCursor();
            break;
        case GameMode::Dialogue:
            video_.setClip(0, 0, Video::SCREEN_W, 154);
            renderer_.renderView(level_, player_.x, player_.y, player_.dir, 0);
            video_.resetClip();
            renderDialogue();
            renderHud();
            renderCursor();
            break;
        case GameMode::Outside:
            renderOutside();
            renderCursor();
            break;
        case GameMode::GameOver:
            video_.clear(0);
            video_.drawText(fontLarge_, 105, 80, "YOU HAVE PERISHED", 7);
            video_.drawText(fontSmall_, 80, 110, "Press Enter to return to Title", 7);
            break;
    }
    video_.present();
}

void Game::run() {
    uint32_t lastTick = SDL_GetTicks();
    while (running_) {
        uint32_t now = SDL_GetTicks();
        uint32_t dt = now - lastTick;
        lastTick = now;
        if (dt > 100) dt = 100;

        handleEvents();
        update(dt);
        render();

        SDL_Delay(16);
    }
}
