#include "anvil_dat.h"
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

bool AnvilDat::load(const Vfs& vfs) {
    std::vector<uint8_t> buf;
    if (!vfs.readFile("ANVIL.DAT", buf) || buf.size() < 6) return false;

    size_t pos = 0;
    auto need = [&](size_t n) { return pos + n <= buf.size(); };

    // 1. Variable store
    if (!need(2)) return false;
    uint16_t varCount = u16le(buf.data() + pos);
    pos += 2;
    if (!need(static_cast<size_t>(varCount) * 2)) return false;
    vars.resize(varCount);
    for (uint16_t i = 0; i < varCount; ++i) {
        vars[i] = s16le(buf.data() + pos);
        pos += 2;
    }

    // 2. Outside nodes (104 bytes each)
    if (!need(2)) return false;
    uint16_t outCount = u16le(buf.data() + pos);
    pos += 2;
    if (!need(static_cast<size_t>(outCount) * 104)) return false;
    outside.resize(outCount);
    for (uint16_t i = 0; i < outCount; ++i) {
        auto& n = outside[i];
        for (int h = 0; h < 16; ++h) {
            n.headings[h].frameId    = s16le(buf.data() + pos);
            n.headings[h].frameCount = s16le(buf.data() + pos + 2);
            n.headings[h].destNode   = s16le(buf.data() + pos + 4);
            pos += 6;
        }
        n.enterX      = s16le(buf.data() + pos + 0);
        n.enterY      = s16le(buf.data() + pos + 2);
        n.enterLevel  = s16le(buf.data() + pos + 4);
        n.enterFacing = s16le(buf.data() + pos + 6);
        pos += 8;
    }

    // 3. Encounter records (41 bytes each)
    if (!need(2)) return false;
    uint16_t encCount = u16le(buf.data() + pos);
    pos += 2;
    if (!need(static_cast<size_t>(encCount) * 41)) return false;
    encounters.resize(encCount);
    for (uint16_t i = 0; i < encCount; ++i) {
        auto& e = encounters[i];
        e.textResId   = u32le(buf.data() + pos + 0);
        e.scriptResId = u32le(buf.data() + pos + 4);
        pos += 8;
        for (int t = 0; t < 16; ++t) {
            e.topics[t].flags   = buf[pos++];
            e.topics[t].topicId = buf[pos++];
        }
        e.visitCount = buf[pos++];
    }

    return true;
}
