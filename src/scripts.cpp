#include "scripts.h"
#include "rpg_tables.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

static constexpr uint8_t HERO_VOICE_OFFSET[5] = {0, 1, 0, 1, 2}; // 0x35c70

static int16_t s16le(const uint8_t* p) {
    return static_cast<int16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}

// ============================================================================
// LevelTriggerVM (ANVIL.EXE 0x12ea4)
// ============================================================================

void LevelTriggerVM::init(DungeonLevel* level, ResourceManager* res, AnvilDat* anvilDat, ScriptHost* host) {
    level_ = level;
    res_ = res;
    anvilDat_ = anvilDat;
    host_ = host;
    std::memset(spokenFlags_, 0, sizeof(spokenFlags_));
}

bool LevelTriggerVM::isDoorCellClear(int x, int y) const {
    if (!level_ || !host_) return true;
    if (host_->playerX && host_->playerY && (*host_->playerX & 63) == (x & 63) && (*host_->playerY & 63) == (y & 63)) {
        return false;
    }
    uint16_t cur = level_->headAt(x, y);
    while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
        const auto& t = level_->things[cur];
        if (t.type != Thing::TYPE_DOOR && t.type != Thing::TYPE_ARCH && t.type != Thing::TYPE_CORPSE) return false;
        cur = t.next;
    }
    return true;
}

void LevelTriggerVM::checkPlayerCellEffects(int x, int y) {
    if (!level_ || !host_ || !host_->playerX || !host_->playerY) return;
    if ((*host_->playerX & 63) != (x & 63) || (*host_->playerY & 63) != (y & 63)) return;

    uint16_t cur = level_->headAt(x, y);
    while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
        const auto& t = level_->things[cur];
        cur = t.next;
        if (!(t.flags & 0x01)) continue;

        if (t.type == Thing::TYPE_TELEPORTER && t.param < level_->teleporters.size()) {
            const auto& td = level_->teleporters[t.param];
            if (host_->teleportPlayer) host_->teleportPlayer(td.destLevel, td.destX, td.destY, td.destFacing);
            return;
        }
        if (t.type == Thing::TYPE_PIT && (t.flags & 0x02)) {
            // Open pit: drop player to destination level/cell (w1=(x<<8)|y, w2=destLevel) + fall damage
            if (host_->damagePlayer) host_->damagePlayer(10);
            if (host_->teleportPlayer && (t.w1 != 0 || t.w2 != 0)) {
                int destX = (t.w1 >> 8) & 63;
                int destY = t.w1 & 63;
                int destLvl = static_cast<int>(t.w2) % 32;
                int curDir = host_->playerDir ? *host_->playerDir : 0;
                host_->teleportPlayer(destLvl, destX, destY, curDir);
            }
            return;
        }
        if (t.type == Thing::TYPE_SLIDE && host_->playerX && host_->playerY) {
            static constexpr int SDX[4] = {0, 1, 0, -1};
            static constexpr int SDY[4] = {-1, 0, 1, 0};
            int sdir = (t.flags >> 4) & 3;
            int nx = (x + SDX[sdir]) & 63;
            int ny = (y + SDY[sdir]) & 63;
            if (level_->isWalkable(nx, ny)) {
                *host_->playerX = nx;
                *host_->playerY = ny;
                return;
            }
        }
        if (t.type == Thing::TYPE_SPINNER && host_->playerDir) {
            *host_->playerDir = (*host_->playerDir + 1) & 3;
        }
        if (t.type == Thing::TYPE_HAZARD && host_->damagePlayer) {
            host_->damagePlayer(5);
        }
        if (t.type == Thing::TYPE_TRIGGER && t.param > 0 && host_->damagePlayer) {
            // 0x0F is floor damage hazard (spikes/lava)
            host_->damagePlayer(t.param);
        }
    }
}

void LevelTriggerVM::checkPressurePlatePress(Thing& plate) {
    if (!level_ || !host_ || !host_->playerX || !host_->playerY) return;
    if (!(plate.flags & 0x01) || plate.frame != 0) return;
    int w = level_->calcCellWeight(plate.x, plate.y, *host_->playerX, *host_->playerY);
    if (w >= static_cast<int>(plate.aux)) {
        plate.frame = 1;
        if ((plate.flags & 0x02) && host_->playSfx) host_->playSfx(307);
        int onTrig = (plate.param >> 8) & 0xFF;
        if (onTrig > 0) execTrigger(onTrig);
    }
}

void LevelTriggerVM::checkPressurePlateRelease(Thing& plate) {
    if (!level_ || !host_ || !host_->playerX || !host_->playerY) return;
    if (!(plate.flags & 0x01) || plate.frame != 1) return;
    int w = level_->calcCellWeight(plate.x, plate.y, *host_->playerX, *host_->playerY);
    if (w < static_cast<int>(plate.aux)) {
        plate.frame = 0;
        if ((plate.flags & 0x02) && host_->playSfx) host_->playSfx(307);
        int offTrig = plate.param & 0xFF;
        if (offTrig > 0) execTrigger(offTrig);
    }
}

void LevelTriggerVM::onCellEntered(int x, int y) {
    if (!level_) return;
    uint16_t cur = level_->headAt(x, y);
    while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
        auto& t = level_->things[cur];
        uint16_t nxt = t.next;
        if (t.type == Thing::TYPE_PLATE) {
            checkPressurePlatePress(t);
        }
        cur = nxt;
    }
    checkPlayerCellEffects(x, y);
}

void LevelTriggerVM::onCellLeft(int x, int y) {
    if (!level_) return;
    uint16_t cur = level_->headAt(x, y);
    while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
        auto& t = level_->things[cur];
        uint16_t nxt = t.next;
        if (t.type == Thing::TYPE_PLATE) {
            checkPressurePlateRelease(t);
        }
        cur = nxt;
    }
}

void LevelTriggerVM::activateCell(int x, int y) {
    if (!level_) return;
    uint16_t cur = level_->headAt(x, y);
    while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
        auto& t = level_->things[cur];
        uint16_t nxt = t.next;
        if (t.type == Thing::TYPE_DOOR || t.type == Thing::TYPE_ARCH) {
            if (t.state == 0) {
                t.state = 1; // let updateDoorAnimations() smoothly animate 0->5
                static constexpr uint8_t DOOR_SFX[24] = {10,12,12,13,9,43,13,10,13,10,10,9,13,9,12,9,10,10,9,9,9,9,9,10};
                if (host_ && host_->playSfx) host_->playSfx(static_cast<uint16_t>(284 + DOOR_SFX[level_->tilesetId % 24]));
            }
        } else if (t.type == Thing::TYPE_SECRET_W1 || t.type == Thing::TYPE_SECRET_W2) {
            t.flags |= 0x01;
            if (host_ && host_->playSfx) host_->playSfx(324); // 284 + 0x28 secret wall SFX
        } else {
            t.flags |= 0x01;
            if (t.type == Thing::TYPE_PLATE) checkPressurePlatePress(t);
        }
        cur = nxt;
    }
    checkPlayerCellEffects(x, y);
}

void LevelTriggerVM::deactivateCell(int x, int y) {
    if (!level_) return;
    uint16_t cur = level_->headAt(x, y);
    while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
        auto& t = level_->things[cur];
        uint16_t nxt = t.next;
        if (t.type == Thing::TYPE_DOOR || t.type == Thing::TYPE_ARCH) {
            if (isDoorCellClear(x, y) && t.state != 0) {
                t.state = 0; // let updateDoorAnimations() smoothly animate 5->0
                static constexpr uint8_t DOOR_SFX[24] = {10,12,12,13,9,43,13,10,13,10,10,9,13,9,12,9,10,10,9,9,9,9,9,10};
                if (host_ && host_->playSfx) host_->playSfx(static_cast<uint16_t>(284 + DOOR_SFX[level_->tilesetId % 24]));
            }
        } else if (t.type == Thing::TYPE_SECRET_W1 || t.type == Thing::TYPE_SECRET_W2) {
            t.flags &= ~0x01u;
            if (host_ && host_->playSfx) host_->playSfx(324);
        } else {
            t.flags &= ~0x01u;
        }
        cur = nxt;
    }
    checkPlayerCellEffects(x, y);
}

void LevelTriggerVM::toggleCell(int x, int y) {
    if (!level_) return;
    uint16_t cur = level_->headAt(x, y);
    while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
        auto& t = level_->things[cur];
        uint16_t nxt = t.next;
        if (t.type == Thing::TYPE_DOOR || t.type == Thing::TYPE_ARCH) {
            static constexpr uint8_t DOOR_SFX[24] = {10,12,12,13,9,43,13,10,13,10,10,9,13,9,12,9,10,10,9,9,9,9,9,10};
            if (t.state == 0) {
                t.state = 1;
                if (host_ && host_->playSfx) host_->playSfx(static_cast<uint16_t>(284 + DOOR_SFX[level_->tilesetId % 24]));
            } else if (isDoorCellClear(x, y)) {
                t.state = 0;
                if (host_ && host_->playSfx) host_->playSfx(static_cast<uint16_t>(284 + DOOR_SFX[level_->tilesetId % 24]));
            }
        } else if (t.type == Thing::TYPE_SECRET_W1 || t.type == Thing::TYPE_SECRET_W2) {
            t.flags ^= 0x01u;
            if (host_ && host_->playSfx) host_->playSfx(324);
        } else {
            t.flags ^= 0x01u;
            if (t.type == Thing::TYPE_PLATE) checkPressurePlatePress(t);
        }
        cur = nxt;
    }
    checkPlayerCellEffects(x, y);
}

void LevelTriggerVM::rebindTrigger(int x, int y, uint8_t param1, int16_t value) {
    if (!level_) return;
    uint16_t cur = level_->headAt(x, y);
    while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
        auto& t = level_->things[cur];
        if (t.type == Thing::TYPE_KEYHOLE) {
            t.aux = static_cast<int8_t>(value & 0xFF);
        } else if (t.type == Thing::TYPE_PLATE || t.type == Thing::TYPE_SWITCH) {
            if (param1 == 0) {
                t.param = static_cast<uint16_t>((t.param & 0x00FFu) | ((static_cast<uint16_t>(value) & 0xFFu) << 8));
            } else {
                t.param = static_cast<uint16_t>((t.param & 0xFF00u) | (static_cast<uint16_t>(value) & 0xFFu));
            }
        }
        cur = t.next;
    }
}

void LevelTriggerVM::playHeroMonologue(int monologueId) {
    if (!res_ || !host_) return;
    if (monologueId <= 0 || monologueId > 32) return;
    if (monologueId > 5 && spokenFlags_[monologueId]) return;
    spokenFlags_[monologueId] = true;

    std::string line = res_->getString(static_cast<uint16_t>(0x0169 + monologueId * 3));
    if (!line.empty() && host_->log) host_->log(line);

    int hIdx = (host_->heroIdx) ? std::clamp(*host_->heroIdx, 0, 4) : 0;
    uint16_t voiceIdx = static_cast<uint16_t>((monologueId - 1) * 3 + HERO_VOICE_OFFSET[hIdx]);
    if (host_->playSpeech) host_->playSpeech(voiceIdx);
}

void LevelTriggerVM::execTrigger(int triggerId) {
    if (!level_ || triggerId < 0 || static_cast<size_t>(triggerId) >= level_->triggerIndices.size()) return;
    size_t idx = level_->triggerIndices[triggerId];
    static constexpr int DX[4] = {0, 1, 0, -1};
    static constexpr int DY[4] = {-1, 0, 1, 0};

    for (size_t i = idx; i < level_->triggerCmds.size(); ++i) {
        const auto& cmd = level_->triggerCmds[i];
        if (cmd.opcode == 0) break;

        switch (cmd.opcode) {
            case 1: activateCell(cmd.x, cmd.y); break;
            case 2: deactivateCell(cmd.x, cmd.y); break;
            case 3: toggleCell(cmd.x, cmd.y); break;
            case 4: rebindTrigger(cmd.x, cmd.y, cmd.param1, cmd.value); break;
            case 5: { // Move sliding block with collision check (and enable continuous glide)
                int bi = level_->findBlockByHome(cmd.x, cmd.y);
                if (bi >= 0) {
                    int d = cmd.param1 & 3;
                    level_->things[bi].aux = static_cast<int8_t>(d);
                    level_->things[bi].flags |= 0x02u;
                    int nx = (level_->things[bi].x + DX[d]) & 63;
                    int ny = (level_->things[bi].y + DY[d]) & 63;
                    if (level_->isWalkable(nx, ny)) {
                        int ox = level_->things[bi].x, oy = level_->things[bi].y;
                        level_->moveThing(bi, nx, ny);
                        onCellLeft(ox, oy);
                        onCellEntered(nx, ny);
                    } else {
                        level_->things[bi].flags &= ~0x02u;
                    }
                }
                break;
            }
            case 6: { // Force-move sliding block
                int bi = level_->findBlockByHome(cmd.x, cmd.y);
                if (bi >= 0) {
                    int d = cmd.param1 & 3;
                    level_->things[bi].aux = static_cast<int8_t>(d);
                    level_->things[bi].flags |= 0x02u;
                    int nx = (level_->things[bi].x + DX[d]) & 63;
                    int ny = (level_->things[bi].y + DY[d]) & 63;
                    level_->moveThing(bi, nx, ny);
                }
                break;
            }
            case 7: { // Stop sliding block
                int bi = level_->findBlockByHome(cmd.x, cmd.y);
                if (bi >= 0) level_->things[bi].flags &= ~0x02u;
                break;
            }
            case 8: { // Spawn & launch item projectile
                int ti = level_->allocThing();
                if (ti >= 0) {
                    auto& t = level_->things[ti];
                    t.type = Thing::TYPE_ITEM;
                    t.param = static_cast<uint16_t>(cmd.value);
                    t.weight = (cmd.value >= 0 && cmd.value < 250) ? RpgTables::ITEM_WEIGHT[cmd.value] : 1;
                    t.resId = makeResId(6, static_cast<uint16_t>(0x011D + cmd.value));
                    level_->linkThing(ti, cmd.x, cmd.y);
                }
                break;
            }
            case 9: // Cast trap spell
                if (host_ && host_->castTrapSpell) {
                    host_->castTrapSpell(cmd.value, cmd.x, cmd.y, cmd.param1 & 3);
                }
                break;
            case 10:
            case 11:
                break; // No-op in ANVIL.EXE
            case 12: // Add journal entry
                if (host_ && host_->addJournal) host_->addJournal(cmd.value);
                break;
            case 13: // Play hero monologue
                playHeroMonologue(cmd.value);
                break;
            default:
                break;
        }
    }
}

// ============================================================================
// EncounterVM (ANVIL.EXE 0x35b00..0x37b62)
// ============================================================================

void EncounterVM::init(AnvilDat* anvilDat, ResourceManager* res, LevelTriggerVM* triggerVm, ScriptHost* host) {
    anvilDat_ = anvilDat;
    res_ = res;
    triggerVm_ = triggerVm;
    host_ = host;
    active_ = false;
    encId_ = -1;
    if (anvilDat_ && !anvilDat_->encounters.empty()) {
        baseTextResId0_ = anvilDat_->encounters[0].textResId;
    }
}

int32_t EncounterVM::resolveVal(int16_t v) const {
    if (v >= 0) return static_cast<int32_t>(v);
    size_t idx = static_cast<size_t>(-v);
    if (anvilDat_ && idx < anvilDat_->vars.size()) return anvilDat_->vars[idx];
    return 0;
}

bool EncounterVM::startEncounter(int encounterId) {
    if (!anvilDat_ || encounterId < 0 || static_cast<size_t>(encounterId) >= anvilDat_->encounters.size()) {
        return false;
    }
    encId_ = encounterId;
    curEnc_ = anvilDat_->encounters[encounterId];
    active_ = true;

    // Initialize reserved global vars[1..7] (0x37508)
    if (anvilDat_->vars.size() > 7) {
        anvilDat_->vars[1] = 0; // 0 = greeting
        anvilDat_->vars[2] = curEnc_.visitCount;
        anvilDat_->vars[3] = (host_ && host_->playerHp && host_->playerMaxHp && *host_->playerHp < *host_->playerMaxHp) ? 1 : 0;
        anvilDat_->vars[4] = (host_ && host_->playerSp) ? static_cast<int16_t>(*host_->playerSp) : 0;
        anvilDat_->vars[5] = 0;
        anvilDat_->vars[6] = (host_ && host_->heroIdx) ? static_cast<int16_t>(*host_->heroIdx) : 0;
        anvilDat_->vars[7] = 1;
    }

    runScript(curEnc_.scriptResId, false);
    return active_;
}

std::vector<EncounterVM::VisibleTopic> EncounterVM::visibleTopics() const {
    std::vector<VisibleTopic> out;
    if (!active_ || !res_) return out;
    for (int i = 0; i < 16; ++i) {
        const auto& tp = curEnc_.topics[i];
        if (tp.topicId > 0 && (tp.flags & 0x01)) {
            VisibleTopic vt;
            vt.slot = i;
            vt.topicId = tp.topicId;
            vt.flags = tp.flags;
            vt.label = res_->getString(static_cast<uint16_t>(0x0B70 + tp.topicId));
            out.push_back(std::move(vt));
        }
    }
    return out;
}

bool EncounterVM::selectTopic(int visibleRow) {
    if (!active_ || !anvilDat_) return false;
    auto vis = visibleTopics();
    if (visibleRow < 0 || static_cast<size_t>(visibleRow) >= vis.size()) return false;

    int slot = vis[visibleRow].slot;
    curEnc_.topics[slot].flags |= 0x04; // mark asked
    if (anvilDat_->vars.size() > 1) {
        anvilDat_->vars[1] = curEnc_.topics[slot].topicId;
    }
    runScript(curEnc_.scriptResId, false);
    return active_;
}

void EncounterVM::endEncounter() {
    if (!active_ || !anvilDat_) return;
    if (anvilDat_->vars.size() > 1) {
        anvilDat_->vars[1] = 0x7FFF; // farewell sentinel
    }
    runScript(curEnc_.scriptResId, true);
    curEnc_.visitCount++;
    if (encId_ >= 0 && static_cast<size_t>(encId_) < anvilDat_->encounters.size()) {
        anvilDat_->encounters[encId_] = curEnc_;
    }
    active_ = false;
    if (host_ && host_->onEndEncounter) host_->onEndEncounter();
}

void EncounterVM::showDialogue(uint32_t baseTextResId, int offset) {
    if (!res_ || !host_) return;
    uint32_t curRes = baseTextResId + static_cast<uint32_t>(offset);
    int hIdx = (host_->heroIdx) ? std::clamp(*host_->heroIdx, 0, 4) : 0;

    // Exact ANVIL.EXE 0x36770..0x367e8: queue each line individually with its speaker
    // (player '{' -> Gold RES.001[0] at y=178, NPC -> Blue RES.001[1] at y=vars[0x67]=20)
    // and its exact RES.007 voice clip index (0x36247).
    for (int safety = 0; safety < 16; ++safety) {
        std::string s = res_->getString(resIndex(curRes));
        if (s.empty()) break;

        bool isPlayer = (!s.empty() && s[0] == '{');
        bool isLast = (!s.empty() && s.back() == '}');

        int voiceIdx = -1;
        if (baseTextResId0_ != 0 && curRes >= baseTextResId0_) {
            uint32_t vIdx = 0x00C6u + (curRes - baseTextResId0_) * 3u + (isPlayer ? HERO_VOICE_OFFSET[hIdx] : 0u);
            if (vIdx < 0xFFFFu) voiceIdx = static_cast<int>(vIdx);
        }

        // Strip leading {X} mood tag or /X directives and trailing '}'
        std::string clean = s;
        if (isPlayer && clean.size() >= 3 && clean[2] == '}') {
            clean = clean.substr(3);
        } else if (!clean.empty() && clean[0] == '/') {
            auto sp = clean.find(' ');
            if (sp != std::string::npos) clean = clean.substr(sp + 1);
        }
        if (!clean.empty() && clean.back() == '}') clean.pop_back();
        while (!clean.empty() && clean[0] == ' ') clean.erase(clean.begin());

        if (!clean.empty() && host_->showDialogueLine) {
            host_->showDialogueLine(clean, isPlayer, voiceIdx);
        }
        if (isLast) break;
        ++curRes;
    }
}

void EncounterVM::runScript(uint32_t scriptResId, bool isExitPass) {
    if (!res_ || !anvilDat_) return;
    const auto* raw = res_->get(scriptResId);
    if (!raw || raw->size() < 4) return;

    int numInstr = static_cast<int>(raw->size() / 4);
    int32_t regs[10] = {};
    int32_t cmpFlag = 0;
    int pc = 0;
    bool halted = false;
    int steps = 0;

    while (!halted && pc >= 0 && pc < numInstr && ++steps < 4096) {
        // Pre-step reserved variable hooks (0x36e12)
        if (anvilDat_->vars.size() > 3 && anvilDat_->vars[3] == 2) {
            if (host_ && host_->healFull) host_->healFull();
            anvilDat_->vars[3] = 0;
        }

        const uint8_t* ip = raw->data() + pc * 4;
        uint8_t op = ip[0];
        uint8_t p1 = ip[1];
        int16_t p2 = s16le(ip + 2);
        bool jumped = false;

        switch (op) {
            case 0x00: halted = true; break;
            case 0x01: if (p1 < 10) regs[p1] = resolveVal(p2); break;
            case 0x02: if (p1 < 10) cmpFlag = regs[p1] - resolveVal(p2); break;
            case 0x03: pc = p2; jumped = true; break;
            case 0x04: if (cmpFlag < 0)  { pc = p2; jumped = true; } break;
            case 0x05: if (cmpFlag <= 0) { pc = p2; jumped = true; } break;
            case 0x06: if (cmpFlag == 0) { pc = p2; jumped = true; } break;
            case 0x07: if (cmpFlag != 0) { pc = p2; jumped = true; } break;
            case 0x08: if (cmpFlag >= 0) { pc = p2; jumped = true; } break;
            case 0x09: if (cmpFlag > 0)  { pc = p2; jumped = true; } break;
            case 0x0A: // UNLOCK_TOPIC
                for (auto& tp : curEnc_.topics) {
                    if (tp.topicId == static_cast<uint8_t>(p2)) { tp.flags |= 0x01; break; }
                }
                break;
            case 0x0B: // LOCK_TOPIC
                for (auto& tp : curEnc_.topics) {
                    if (tp.topicId == static_cast<uint8_t>(p2)) { tp.flags &= ~0x01u; break; }
                }
                break;
            case 0x0C: // MARK_OTHER_TOPIC
                if (p1 < anvilDat_->encounters.size()) {
                    for (auto& tp : anvilDat_->encounters[p1].topics) {
                        if (tp.topicId == static_cast<uint8_t>(p2)) { tp.flags |= 0x02; break; }
                    }
                }
                break;
            case 0x0D: // EXIT_ENCOUNTER
                if (p1 == 1 && host_ && host_->despawnCurrentNpc) host_->despawnCurrentNpc(encId_);
                else if (p1 == 2 && host_ && host_->killPlayer) host_->killPlayer();
                if (!isExitPass) endEncounter();
                halted = true;
                break;
            case 0x0E: // SAY
                showDialogue(curEnc_.textResId, resolveVal(p2));
                break;
            case 0x0F: // STORE_VAR
                if (p1 < 10) {
                    if (p2 == 8) {
                        if (host_ && host_->addJournal) host_->addJournal(regs[p1]);
                    } else if (p2 >= 0 && static_cast<size_t>(p2) < anvilDat_->vars.size()) {
                        anvilDat_->vars[p2] = static_cast<int16_t>(regs[p1]);
                    }
                }
                break;
            case 0x10: // ADD_REG
                if (p1 < 10) regs[p1] += static_cast<int32_t>(p2);
                break;
            case 0x11: // NPC_ANIM (ANVIL.EXE 0x371xx: update current NPC animation frame)
                if (host_ && host_->setNpcFrame) {
                    host_->setNpcFrame(static_cast<uint8_t>(resolveVal(p2) & 0xFF));
                }
                break;
            case 0x12: { // GIVE_TAKE_ITEM
                uint16_t itemId = static_cast<uint16_t>(resolveVal(p2));
                if (p1 == 0) {
                    if (host_ && host_->giveItem) host_->giveItem(itemId);
                } else {
                    if (host_ && host_->hasOrTakeItem) host_->hasOrTakeItem(itemId, true);
                }
                break;
            }
            case 0x13: { // SPELL_OP
                int v = resolveVal(p2);
                if (p1 == 0 && host_ && host_->learnSpell) host_->learnSpell(v);
                break;
            }
            case 0x14: // TRIGGER
                if (triggerVm_) triggerVm_->execTrigger(resolveVal(p2));
                break;
            case 0x15: { // HAS_ITEM
                uint16_t itemId = static_cast<uint16_t>(resolveVal(p2));
                bool has = (host_ && host_->hasOrTakeItem) ? host_->hasOrTakeItem(itemId, false) : false;
                cmpFlag = has ? 0 : 1;
                break;
            }
            case 0x16: // WAIT (queue brief dialogue pause)
                if (host_ && host_->waitDialogueMs) {
                    int ticks = std::clamp(resolveVal(p2), 1, 60);
                    host_->waitDialogueMs(static_cast<uint32_t>(ticks) * 100u);
                }
                break;
            case 0x17: { // PLAY_DFA
                char buf[32];
                std::snprintf(buf, sizeof(buf), "anim%02d.dfa", resolveVal(p2));
                if (host_ && host_->playDfa) host_->playDfa(buf);
                break;
            }
            default:
                break;
        }
        if (!jumped) ++pc;
    }
}

// ============================================================================
// AnimScript (RES.000[2..121])
// ============================================================================

bool AnimScript::load(ResourceManager& res, uint16_t res000Index) {
    states.clear();
    rawBytecode.clear();
    std::memset(stateOffsets, 0, sizeof(stateOffsets));
    numRawStates = 0;
    const auto* raw = res.get(0, res000Index);
    if (!raw || raw->empty()) return false;

    // Exact ANVIL.EXE 0x1d949..0x1d9f0:
    // Frame indices are 1-based (offset = -1) unless the script starts with 0x9F (offset = 0).
    // Bytes <= 0xAB (as signed int8_t <= -0x55) are control opcodes (0x9D = end of state, 0x9E..0xAB = jump/SFX/hit).
    // Signed negative bytes > 0xAB (0xAC..0xFF) encode horizontally flipped frames: (-b) + 100 + offset.
    int frameOffset = -1;
    size_t startIdx = 0;
    if ((*raw)[0] == 0x9F) {
        frameOffset = 0;
        startIdx = 1;
    }

    // Build exact ANVIL.EXE 0x7eef0 raw bytecode & stateOffsets[0..9] (used verbatim by NPCs at 0x1c4a7..0x1c58c)
    rawBytecode.resize(raw->size(), 0);
    int maxRawStates = (res000Index >= 52) ? 10 : 6;
    size_t c = startIdx;
    for (int st = 0; st < maxRawStates && c < raw->size(); ++st) {
        stateOffsets[st] = static_cast<uint16_t>(c);
        numRawStates = st + 1;
        while (c < raw->size()) {
            int8_t sb = static_cast<int8_t>((*raw)[c]);
            int8_t outByte = sb;
            if (sb <= -0x55) {
                outByte = sb;
            } else if (sb < 0) {
                outByte = static_cast<int8_t>((-static_cast<int>(sb)) + 100 + frameOffset);
            } else {
                outByte = static_cast<int8_t>(static_cast<int>(sb) + frameOffset);
            }
            rawBytecode[c] = outByte;
            ++c;
            if (sb == static_cast<int8_t>(0x9D)) break;
        }
    }

    std::vector<Step> cur;
    bool pendingHit = false;
    int8_t pendingSfx = -2;
    for (size_t i = startIdx; i < raw->size(); ++i) {
        uint8_t b = (*raw)[i];
        int8_t sb = static_cast<int8_t>(b);
        if (b == 0x9D) {
            states.push_back(std::move(cur));
            cur.clear();
            pendingHit = false;
            pendingSfx = -2;
        } else if (b == 0x9E) {
            // Exact ANVIL.EXE 0x1a0d7: 0x9E triggers monster melee hit on the active attack frame
            if (!cur.empty()) cur.back().hitTrigger = true;
            else pendingHit = true;
        } else if (b == 0xA5) {
            // Exact ANVIL.EXE 0x1a108: ambient vocal SFX (slot -1)
            pendingSfx = -1;
        } else if (b >= 0xA6 && b <= 0xAB) {
            // Exact ANVIL.EXE 0x1a0eb..0x1a100: monster SFX slot = (-sb) - 0x55 = 0xAB - b (0..5)
            pendingSfx = static_cast<int8_t>(0xAB - b);
        } else if (sb <= -0x55) {
            continue;
        } else if (sb < 0) {
            // Horizontally flipped frame (e.g. 0xF0 = -16 -> frame 15 flipped)
            int f = (-static_cast<int>(sb)) + frameOffset;
            cur.push_back({static_cast<uint8_t>(std::max(0, f)), true, pendingHit, pendingSfx});
            pendingHit = false;
            pendingSfx = -2;
        } else {
            int f = static_cast<int>(b) + frameOffset;
            cur.push_back({static_cast<uint8_t>(std::max(0, f)), false, pendingHit, pendingSfx});
            pendingHit = false;
            pendingSfx = -2;
        }
    }
    if (!cur.empty()) states.push_back(std::move(cur));
    return !states.empty() || !rawBytecode.empty();
}

uint8_t AnimScript::sampleFrame(int stateIdx, int tick, bool* outFlipH, bool* outHit, int8_t* outSfxSlot) const {
    if (outFlipH) *outFlipH = false;
    if (outHit) *outHit = false;
    if (outSfxSlot) *outSfxSlot = -2;
    if (states.empty()) return 0;
    int idx = std::clamp(stateIdx, 0, static_cast<int>(states.size()) - 1);
    if (states[idx].empty()) {
        // ANVIL.EXE 0x1f1f6: empty state falls back to State 3 (Idle), then first non-empty state
        if (states.size() > 3 && !states[3].empty()) idx = 3;
        else {
            for (int k = 0; k < static_cast<int>(states.size()); ++k) {
                if (!states[k].empty()) { idx = k; break; }
            }
        }
    }
    const auto& st = states[idx];
    if (st.empty()) return 0;
    const auto& step = st[static_cast<size_t>(tick) % st.size()];
    if (outFlipH) *outFlipH = step.flipH;
    if (outHit) *outHit = step.hitTrigger;
    if (outSfxSlot) *outSfxSlot = step.sfxSlot;
    return step.frame;
}
