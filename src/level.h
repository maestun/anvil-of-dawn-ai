#pragma once
#include "res.h"
#include "vfs.h"
#include <array>
#include <cstdint>
#include <vector>

// Matches ANVIL.EXE runtime Thing (stride 0x17 = 23 bytes at 0x79514)
struct Thing {
    static constexpr uint8_t TYPE_FREE       = 0xFF;
    static constexpr uint8_t TYPE_ITEM       = 0x01;
    static constexpr uint8_t TYPE_MONSTER    = 0x02;
    static constexpr uint8_t TYPE_NPC        = 0x03;
    static constexpr uint8_t TYPE_PROP       = 0x05;
    static constexpr uint8_t TYPE_CORPSE     = 0x06; // Exact ANVIL.EXE 0x1bf8c: dead monster corpse (never blocks!)
    static constexpr uint8_t TYPE_ARCH       = 0x07;
    static constexpr uint8_t TYPE_TRAP       = 0x08;
    static constexpr uint8_t TYPE_CONTAINER  = 0x09;
    static constexpr uint8_t TYPE_PLATE      = 0x0B;
    static constexpr uint8_t TYPE_TRIGGER    = 0x0F;
    static constexpr uint8_t TYPE_TELEPORTER = 0x10;
    static constexpr uint8_t TYPE_PIT        = 0x11;
    static constexpr uint8_t TYPE_SPINNER    = 0x12;
    static constexpr uint8_t TYPE_SLIDE      = 0x13;
    static constexpr uint8_t TYPE_SWITCH     = 0x14;
    static constexpr uint8_t TYPE_WALL_DECAL = 0x15;
    static constexpr uint8_t TYPE_DOOR       = 0x16;
    static constexpr uint8_t TYPE_SECRET_W1  = 0x17;
    static constexpr uint8_t TYPE_SECRET_W2  = 0x18;
    static constexpr uint8_t TYPE_STAIRS     = 0x19;
    static constexpr uint8_t TYPE_KEYHOLE    = 0x1B;
    static constexpr uint8_t TYPE_HAZARD     = 0x1E;
    static constexpr uint8_t TYPE_SPECIAL    = 0x1F;
    static constexpr uint8_t TYPE_DECAL5     = 0x21;
    static constexpr uint8_t TYPE_DECAL6     = 0x22;

    int32_t  x = 0;
    int32_t  y = 0;
    uint32_t resId = 0;
    uint16_t param = 0;
    uint16_t next = 0xFFFF;
    uint8_t  flags = 0;   // bits 0..3: active/vis/flip; bits 4..7: facing (0..3 or 0xF)
    uint8_t  type = TYPE_FREE;
    uint8_t  frame = 0;
    uint8_t  state = 0;   // e.g. door open(1)/closed(0)
    int8_t   aux = 0;
    uint8_t  weight = 0;
    uint8_t  extra = 0;
    uint16_t w1 = 0, w2 = 0, w3 = 0; // preserved raw params for doors/teleporters/triggers
};

struct MonsterInstance {
    bool active = false;
    uint16_t thingIdx = 0xFFFF;
    uint16_t monsterType = 0;
    bool isNpc = false;
    int hp = 30;
    int maxHp = 30;
    int attackDmg = 6;
    int animFrame = 0;
    uint8_t animState = 3; // Exact ANVIL.EXE AnimScript states: 0=attack, 1=death, 2=hurt, 3=idle, 4=walk, 5=ranged
    int animStep = 0;
    uint32_t animTimerMs = 0;
    bool wasAdjacent = false;
    uint32_t lastMoveMs = 0;
    uint32_t lastAttackMs = 0;
    uint32_t frozenMs = 0; // Shackles of Ice hold duration (ANVIL.EXE spell 12)
    uint32_t overlayResId = 0; // Exact ANVIL.EXE [ebx + 0x00] secondary overlay D3GR (NPC talking mouth / cloak)
    uint8_t overlayFrame = 0;  // Exact ANVIL.EXE [ebx + 0x21] overlay frame (0 = none)
    uint16_t animPos = 0;      // Exact ANVIL.EXE [ebx + 0x24] byte offset in NPC AnimScript bytecode
    std::vector<uint16_t> lootItems;
};

struct TeleporterDest {
    uint8_t destX = 0;
    uint8_t destY = 0;
    uint8_t destLevel = 0;
    uint8_t destFacing = 0;
};

struct TriggerCmd {
    uint8_t opcode = 0;
    uint8_t param1 = 0;
    uint8_t x = 0;
    uint8_t y = 0;
    int16_t value = 0;
};

class DungeonLevel {
public:
    static constexpr int MAP_SIZE = 64;
    static constexpr int MAX_THINGS = 1000;
    static constexpr int MAX_MONSTERS = 100;
    static constexpr int MAX_TELEPORTERS = 40;

    bool load(const Vfs& vfs, int levelId);

    uint8_t cell(int x, int y) const {
        return mapGrid[((y & 63) << 6) | (x & 63)];
    }
    uint8_t& cell(int x, int y) {
        return mapGrid[((y & 63) << 6) | (x & 63)];
    }
    uint8_t flagsAt(int x, int y) const {
        return mapFlags[((y & 63) << 6) | (x & 63)];
    }
    uint8_t& flagsAt(int x, int y) {
        return mapFlags[((y & 63) << 6) | (x & 63)];
    }
    uint16_t headAt(int x, int y) const {
        return cellThingHead[((y & 63) << 6) | (x & 63)];
    }

    bool isWalkable(int x, int y) const;
    static bool isWalkableProp(uint32_t resId);
    int calcCellWeight(int x, int y, int playerX, int playerY) const;
    int findBlockByHome(int homeX, int homeY) const;
    int allocThing();
    void linkThing(int idx, int x, int y);
    void unlinkThing(int idx);
    void moveThing(int idx, int nx, int ny);

    // Tileset base resource ID in RES.004: 0x80040000 + tilesetId * 27
    uint32_t tilesetBaseRes() const {
        return makeResId(4, static_cast<uint16_t>(tilesetId * 27));
    }

    int levelId = 0;
    uint8_t version = 5;
    uint8_t tilesetId = 0;

    std::array<uint8_t, MAP_SIZE * MAP_SIZE> mapGrid{};
    std::array<uint8_t, MAP_SIZE * MAP_SIZE> mapFlags{};
    std::array<uint16_t, MAP_SIZE * MAP_SIZE> cellThingHead{};

    std::array<Thing, MAX_THINGS> things{};
    std::vector<MonsterInstance> monsters;
    std::vector<TeleporterDest> teleporters;
    std::vector<uint16_t> triggerIndices;
    std::vector<TriggerCmd> triggerCmds;

    // Find a walkable starting position on the level (fallback when entering directly)
    void findStartCell(int& outX, int& outY, int& outDir) const;
};
