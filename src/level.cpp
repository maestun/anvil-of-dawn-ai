#include "level.h"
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

bool DungeonLevel::isWalkable(int x, int y) const {
    uint8_t c = cell(x, y);
    if (c != 0xFF && c != 0x02) return false;
    // Check for closed doors or live monsters blocking the tile
    uint16_t cur = headAt(x, y);
    while (cur != 0xFFFF && cur < MAX_THINGS) {
        const auto& t = things[cur];
        if (t.type == Thing::TYPE_DOOR && t.state == 0) return false;
        if (t.type == Thing::TYPE_MONSTER && t.state == 0) return false;
        cur = t.next;
    }
    return true;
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
                m.maxHp = 25 + (param % 15) * 5;
                m.hp = m.maxHp;
                m.attackDmg = 4 + (param % 8);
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
            case 19: case 20:
                t.type = Thing::TYPE_ARCH;
                t.resId = baseRes + 4;
                break;
            case 21:
                t.type = Thing::TYPE_PLATE;
                t.resId = makeResId(1, static_cast<uint16_t>(0x0024 + tilesetId));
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
                break;
            case 26:
                t.type = Thing::TYPE_KEYHOLE;
                t.resId = baseRes + w3;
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
