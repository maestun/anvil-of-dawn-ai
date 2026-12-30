#include "level.h"
#include "rpg_tables.h"
#include <cstdlib>
#include <cstring>

static uint16_t u16le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

static int16_t s16le(const uint8_t* p) {
    return static_cast<int16_t>(u16le(p));
}

static uint32_t u32le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

int DungeonLevel::allocThing() {
    for (int i = 0; i < MAX_THINGS; ++i) {
        if (things[i].type == Thing::TYPE_FREE) {
            things[i] = Thing{};
            return i;
        }
    }
    return -1;
}

void DungeonLevel::linkThing(int idx, int x, int y) {
    if (idx < 0 || idx >= MAX_THINGS) return;
    x &= 63; y &= 63;
    things[idx].x = x;
    things[idx].y = y;
    int cellIdx = (y << 6) | x;
    things[idx].next = cellThingHead[cellIdx];
    cellThingHead[cellIdx] = static_cast<uint16_t>(idx);
}

void DungeonLevel::unlinkThing(int idx) {
    if (idx < 0 || idx >= MAX_THINGS) return;
    int x = things[idx].x & 63;
    int y = things[idx].y & 63;
    int cellIdx = (y << 6) | x;
    uint16_t* cur = &cellThingHead[cellIdx];
    while (*cur != 0xFFFF) {
        if (*cur == static_cast<uint16_t>(idx)) {
            *cur = things[idx].next;
            things[idx].next = 0xFFFF;
            return;
        }
        cur = &things[*cur].next;
    }
}

void DungeonLevel::moveThing(int idx, int nx, int ny) {
    unlinkThing(idx);
    linkThing(idx, nx, ny);
}

bool DungeonLevel::isWalkableProp(uint32_t resId) {
    // Exact ANVIL.EXE 0x205fc..0x20649 + 0x206d2..0x20825 walkable TYPE_PROP table (resId - 0x8003006d)
    if (resFileNum(resId) != 3) return false;
    int idx = static_cast<int>(resIndex(resId)) - 0x6D;
    if (idx >= 0x09 && idx <= 0x0F) return true; // includes warp portal 0x7A (0x0D)
    if (idx == 0x26 || idx == 0x27) return true;
    if (idx == 0x2C) return true;                // warp portal 0x99
    if (idx == 0x35 || idx == 0x36) return true;
    if (idx == 0x38 || idx == 0x39) return true;
    if (idx == 0x40 || idx == 0x41) return true;
    if (idx == 0x4C) return true;
    if (idx == 0x53) return true;                // warp portal 0xC0
    return false;
}

bool DungeonLevel::isWalkable(int x, int y) const {
    uint8_t c = cell(x, y);
    if (c != 0xFF && c != 0x02) return false;
    // Exact ANVIL.EXE 0x2064c..0x2096b collision checks
    uint16_t cur = headAt(x, y);
    while (cur != 0xFFFF && cur < MAX_THINGS) {
        const auto& t = things[cur];
        // Note: TYPE_DOOR (case 12) with w1/w2 set is a walkable staircase/portal;
        // TYPE_ARCH (case 19/20) is a blocking double door until opened (state != 0).
        if (t.type == Thing::TYPE_DOOR && t.w1 == 0 && t.w2 == 0 && t.state == 0) return false;
        if (t.type == Thing::TYPE_ARCH && t.state == 0) return false;
        // Exact ANVIL.EXE 0x208ee..0x208fb: TYPE_SECRET_W1 (0x17) blocks when (flags & 0x01) == 0, walkable when (flags & 0x01) != 0!
        if (t.type == Thing::TYPE_SECRET_W1 && !(t.flags & 0x01)) return false;
        // Magical forcefield / special barrier (TYPE_SPECIAL 0x1F) blocks when active (flags & 0x01)
        if (t.type == Thing::TYPE_SPECIAL && (t.flags & 0x01)) return false;
        // Dead/dying monsters (TYPE_CORPSE, state != 0, or solid bit 0x02 cleared) NEVER block movement
        if (t.type == Thing::TYPE_MONSTER && t.state == 0 && (t.flags & 0x02)) return false;
        if (t.type == Thing::TYPE_NPC && (t.flags & 0x02)) return false;
        if (t.type == Thing::TYPE_PROP && (t.flags & 0x02) && !isWalkableProp(t.resId)) return false;
        if (t.type == Thing::TYPE_CONTAINER) return false;
        cur = t.next;
    }
    return true;
}

int DungeonLevel::calcCellWeight(int x, int y, int playerX, int playerY) const {
    int total = 0;
    if ((x & 63) == (playerX & 63) && (y & 63) == (playerY & 63)) {
        total += 100;
    }
    uint16_t cur = headAt(x, y);
    while (cur != 0xFFFF && cur < MAX_THINGS) {
        const auto& t = things[cur];
        if (t.type == Thing::TYPE_ITEM) total += std::max<int>(1, t.weight);
        else if (t.type == Thing::TYPE_MONSTER && t.state == 0) total += 100;
        else if (t.type == Thing::TYPE_TRAP || t.type == Thing::TYPE_CONTAINER) total += 100;
        cur = t.next;
    }
    return total;
}

int DungeonLevel::findBlockByHome(int homeX, int homeY) const {
    uint16_t packed = static_cast<uint16_t>(((homeX & 0xFF) << 8) | (homeY & 0xFF));
    for (int i = 0; i < MAX_THINGS; ++i) {
        const auto& t = things[i];
        if ((t.type == Thing::TYPE_TRAP || t.type == 0x0C || t.type == 0x0D) && t.param == packed) {
            return i;
        }
    }
    return -1;
}

bool DungeonLevel::load(const Vfs& vfs, int lid) {
    levelId = lid;
    mapGrid.fill(0);
    mapFlags.fill(0);
    cellThingHead.fill(0xFFFF);
    for (auto& t : things) t = Thing{};
    monsters.clear();
    teleporters.clear();
    triggerIndices.clear();
    triggerCmds.clear();

    std::vector<uint8_t> raw;
    size_t pos = 0;

    if (lid == 99) {
        if (!vfs.readFile("AOD99.LVL", raw)) return false;
        pos = 0;
    } else {
        if (!vfs.readFile("LEVELS.DAT", raw) || raw.size() < 8) return false;
        uint32_t count = u32le(raw.data());
        if (lid < 0 || static_cast<uint32_t>(lid) >= count) return false;
        if (4 + static_cast<size_t>(lid + 1) * 4 > raw.size()) return false;
        pos = u32le(raw.data() + 4 + lid * 4);
    }

    auto need = [&](size_t n) { return pos + n <= raw.size(); };

    // 1. 128-byte LevelHeader
    if (!need(128)) return false;
    version   = raw[pos + 0];
    tilesetId = raw[pos + 1];
    pos += 128;

    // 2. 64x64 Map Grid
    if (!need(4096)) return false;
    std::memcpy(mapGrid.data(), raw.data() + pos, 4096);
    pos += 4096;

    uint32_t baseRes = tilesetBaseRes();

    // 3. Section 1: 5-byte Entity records until type == 0
    int lastMonsterIdx = -1;
    int lastMonsterX = -1, lastMonsterY = -1;
    while (need(5)) {
        uint8_t x = raw[pos + 0];
        uint8_t y = raw[pos + 1];
        uint8_t type = raw[pos + 2];
        uint16_t param = u16le(raw.data() + pos + 3);
        pos += 5;
        if (type == 0) break;

        if (type == 20 && lastMonsterIdx >= 0 && x == lastMonsterX && y == lastMonsterY) {
            // Item carried by immediately preceding monster
            monsters[lastMonsterIdx].lootItems.push_back(param);
            continue;
        }

        int tidx = allocThing();
        if (tidx < 0) continue;
        auto& t = things[tidx];
        t.param = param;
        t.flags = 0x03;

        switch (type) {
            case 1: case 2: case 3:
                t.type = Thing::TYPE_TRAP;
                t.resId = makeResId(1, 0x001A);
                t.aux = static_cast<int8_t>(type);
                break;
            case 4: { // Monster
                t.type = Thing::TYPE_MONSTER;
                t.resId = makeResId(3, param);
                MonsterInstance m;
                m.active = true;
                m.thingIdx = static_cast<uint16_t>(tidx);
                m.monsterType = param;
                m.isNpc = false;
                // Exact ANVIL.EXE 0x1dcf3..0x1dd35: monster table at 0x657fc (hpBonus + hpDice6*d6, atkDmg)
                const auto& ms = RpgTables::MONSTER_STATS[param < 50 ? param : 0];
                int rolledHp = ms.hpBonus;
                for (int d = 0; d < ms.hpDice6; ++d) rolledHp += 1 + (std::rand() % 6);
                m.maxHp = std::max(1, rolledHp);
                m.hp = m.maxHp;
                m.attackDmg = std::max<int>(1, ms.atkDmg);
                t.param = static_cast<uint16_t>(monsters.size());
                lastMonsterIdx = static_cast<int>(monsters.size());
                lastMonsterX = x; lastMonsterY = y;
                monsters.push_back(m);
                break;
            }
            case 5: { // NPC
                t.type = Thing::TYPE_NPC;
                t.resId = makeResId(3, static_cast<uint16_t>(param + 0x32));
                MonsterInstance m;
                m.active = true;
                m.thingIdx = static_cast<uint16_t>(tidx);
                m.monsterType = param;
                m.isNpc = true;
                t.param = static_cast<uint16_t>(monsters.size());
                monsters.push_back(m);
                lastMonsterIdx = -1;
                break;
            }
            case 6: // Static prop
                t.type = Thing::TYPE_PROP;
                t.resId = makeResId(3, static_cast<uint16_t>(0x6D + (param & 0xFF)));
                t.aux = static_cast<int8_t>(param >> 8);
                lastMonsterIdx = -1;
                break;
            case 7: // Container/chest
                t.type = Thing::TYPE_CONTAINER;
                t.resId = makeResId(1, 0x001B);
                lastMonsterIdx = -1;
                break;
            case 20: // Item on floor
                t.type = Thing::TYPE_ITEM;
                t.resId = makeResId(6, static_cast<uint16_t>(0x011D + param));
                break;
            default:
                t.type = Thing::TYPE_FREE;
                continue;
        }
        linkThing(tidx, x, y);
    }

    // 4. Section 2: 10-byte Feature/Wall-Object records until type == 0
    while (need(10)) {
        uint8_t x = raw[pos + 0];
        uint8_t y = raw[pos + 1];
        uint8_t type = raw[pos + 2];
        uint8_t flags = raw[pos + 3];
        uint16_t w1 = u16le(raw.data() + pos + 4);
        uint16_t w2 = u16le(raw.data() + pos + 6);
        uint16_t w3 = u16le(raw.data() + pos + 8);
        pos += 10;
        if (type == 0) break;

        if (type == 27) {
            flagsAt(x, y) |= 0x80; // monster-blocking cell
            continue;
        }

        int tidx = allocThing();
        if (tidx < 0) continue;
        auto& t = things[tidx];
        t.flags = flags;
        t.w1 = w1; t.w2 = w2; t.w3 = w3;
        t.param = w1;

        switch (type) {
            case 9:
                t.type = Thing::TYPE_TRIGGER;
                t.resId = makeResId(1, 0x001C);
                break;
            case 10: {
                t.type = Thing::TYPE_TELEPORTER;
                t.resId = makeResId(1, 0x001D);
                TeleporterDest td;
                td.destX = static_cast<uint8_t>(w1 >> 8);
                td.destY = static_cast<uint8_t>(w1 & 0xFF);
                td.destLevel = static_cast<uint8_t>(w2 >> 8);
                td.destFacing = static_cast<uint8_t>(w2 & 0xFF);
                t.param = static_cast<uint16_t>(teleporters.size());
                teleporters.push_back(td);
                break;
            }
            case 11:
                t.type = Thing::TYPE_PIT;
                t.resId = baseRes + 13;
                t.aux = static_cast<int8_t>(w2);
                break;
            case 12:
                t.type = Thing::TYPE_DOOR;
                t.resId = baseRes + (((flags >> 4) & 1) ? 8 : 7);
                t.state = 0; // closed
                break;
            case 13:
                t.type = Thing::TYPE_STAIRS;
                t.resId = baseRes + w3;
                break;
            case 14: case 15:
                t.type = Thing::TYPE_SPINNER;
                break;
            case 16:
                t.type = Thing::TYPE_SLIDE;
                break;
            case 17:
                t.type = Thing::TYPE_HAZARD;
                break;
            case 18:
                t.type = Thing::TYPE_SPECIAL;
                t.resId = makeResId(5, 0x008F);
                break;
            case 19: case 20: {
                t.type = Thing::TYPE_ARCH;
                t.resId = baseRes + 4;
                t.state = (flags & 0x02) ? 0 : 1; // closed double doors when visible flag bit 1 is set
                // Determine passage orientation for ANVIL.EXE 0x200be..0x20108 front (0..4) vs side (5..9) frames:
                // 0 = N/S passage (walls on W/E), 1 = E/W passage (walls on N/S).
                bool wallNS = (cell(x, (y - 1) & 63) <= 1) || (cell(x, (y + 1) & 63) <= 1);
                bool wallEW = (cell((x - 1) & 63, y) <= 1) || (cell((x + 1) & 63, y) <= 1);
                t.aux = (wallNS && !wallEW) ? 1 : 0;
                break;
            }
            case 21:
                t.type = Thing::TYPE_PLATE;
                t.resId = makeResId(1, static_cast<uint16_t>(0x0024 + tilesetId));
                // Exact LEVELS.DAT layout: w1 = pressTriggerId, w2 = releaseTriggerId, w3 = weight threshold
                t.param = static_cast<uint16_t>(((w1 & 0xFFu) << 8) | (w2 & 0xFFu));
                t.aux = static_cast<int8_t>(std::min<uint16_t>(w3, 127));
                t.frame = 0; // UP
                break;
            case 22:
                t.type = Thing::TYPE_SECRET_W2;
                t.resId = baseRes;
                break;
            case 23:
                t.type = Thing::TYPE_SECRET_W1;
                t.resId = baseRes;
                break;
            case 24:
                if (w3 == 5) { t.type = Thing::TYPE_DECAL5; t.resId = baseRes + 5; }
                else if (w3 == 6) { t.type = Thing::TYPE_DECAL6; t.resId = baseRes + 6; }
                else { t.type = Thing::TYPE_WALL_DECAL; t.resId = baseRes + w3; }
                break;
            case 25:
                t.type = Thing::TYPE_SWITCH;
                t.resId = baseRes + w3;
                // Exact LEVELS.DAT & ANVIL.EXE 0x21b39 layout: w1 = onTriggerId (high byte), w2 = offTriggerId (low byte)
                t.param = static_cast<uint16_t>(((w1 & 0xFFu) << 8) | (w2 & 0xFFu));
                t.state = 0;  // OFF
                break;
            case 26:
                t.type = Thing::TYPE_KEYHOLE;
                t.resId = baseRes + w3;
                t.param = w1; // required key itemId
                t.aux = static_cast<int8_t>(w2 & 0xFF); // triggerId
                break;
            default:
                t.type = Thing::TYPE_FREE;
                continue;
        }
        linkThing(tidx, x, y);
    }

    // 5. Section 3: Level Trigger Table
    if (need(2)) {
        uint16_t idxCount = u16le(raw.data() + pos);
        pos += 2;
        if (need(static_cast<size_t>(idxCount) * 2)) {
            triggerIndices.resize(idxCount);
            for (uint16_t i = 0; i < idxCount; ++i) {
                triggerIndices[i] = u16le(raw.data() + pos);
                pos += 2;
            }
        }
    }
    if (need(2)) {
        uint16_t cmdCount = u16le(raw.data() + pos);
        pos += 2;
        if (need(static_cast<size_t>(cmdCount) * 6)) {
            triggerCmds.resize(cmdCount);
            for (uint16_t i = 0; i < cmdCount; ++i) {
                triggerCmds[i].opcode = raw[pos + 0];
                triggerCmds[i].param1 = raw[pos + 1];
                triggerCmds[i].x      = raw[pos + 2];
                triggerCmds[i].y      = raw[pos + 3];
                triggerCmds[i].value  = s16le(raw.data() + pos + 4);
                pos += 6;
            }
        }
    }

    return true;
}

void DungeonLevel::findStartCell(int& outX, int& outY, int& outDir) const {
    static const int dx[4] = {0, 1, 0, -1};
    static const int dy[4] = {-1, 0, 1, 0};

    // Prefer an interior corridor cell (open cell with at least 1 solid wall adjacent and 1 open neighbor ahead)
    for (int y = 4; y < MAP_SIZE - 4; ++y) {
        for (int x = 4; x < MAP_SIZE - 4; ++x) {
            if (cell(x, y) != 0xFF) continue;
            int wallNeighbors = 0;
            int openDir = -1;
            for (int d = 0; d < 4; ++d) {
                uint8_t nc = cell(x + dx[d], y + dy[d]);
                if (nc == 0 || nc == 1) ++wallNeighbors;
                else if (nc == 0xFF && openDir < 0) openDir = d;
            }
            if (wallNeighbors >= 2 && openDir >= 0) {
                outX = x; outY = y; outDir = openDir;
                return;
            }
        }
    }
    // Fallback: any open cell with a wall neighbor
    for (int y = 1; y < MAP_SIZE - 1; ++y) {
        for (int x = 1; x < MAP_SIZE - 1; ++x) {
            if (cell(x, y) == 0xFF) {
                for (int d = 0; d < 4; ++d) {
                    if (cell(x + dx[d], y + dy[d]) == 0xFF) {
                        outX = x; outY = y; outDir = d;
                        return;
                    }
                }
            }
        }
    }
    outX = 32; outY = 32; outDir = 0;
}
