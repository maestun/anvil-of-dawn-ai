#pragma once
#include "vfs.h"
#include <cstdint>
#include <vector>

struct OutsideHeading {
    int16_t frameId = 0;    // base frame in RES.002 (if < 0, resolved via varStore[-val])
    int16_t frameCount = 0;
    int16_t destNode = 0;   // 0 or 0xFE = blocked, 0xFF = enter dungeon, 0x63 = ending
};

struct OutsideNode {
    OutsideHeading headings[16];
    int16_t enterX = 0;
    int16_t enterY = 0;
    int16_t enterLevel = 0;
    int16_t enterFacing = 0;
};

struct EncounterTopic {
    uint8_t flags = 0;      // bit 0 = visible, bit 1 = unlocked, bit 2 = asked
    uint8_t topicId = 0;    // string RES.000 index = 0x0B70 + topicId
};

struct EncounterRecord {
    uint32_t textResId = 0;
    uint32_t scriptResId = 0;
    EncounterTopic topics[16];
    uint8_t visitCount = 0;
};

class AnvilDat {
public:
    bool load(const Vfs& vfs);

    int16_t resolveVal(int16_t v) const {
        if (v < 0) {
            size_t idx = static_cast<size_t>(-v);
            return (idx < vars.size()) ? vars[idx] : 0;
        }
        return v;
    }

    std::vector<int16_t> vars;
    std::vector<OutsideNode> outside;
    std::vector<EncounterRecord> encounters;
};
