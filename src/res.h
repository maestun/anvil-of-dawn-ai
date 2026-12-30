#pragma once
#include "vfs.h"
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

constexpr uint32_t RES_ID_FLAG = 0x80000000u;

inline constexpr uint32_t makeResId(uint16_t fileNum, uint16_t index) {
    return RES_ID_FLAG | (static_cast<uint32_t>(fileNum & 0x7FFFu) << 16) | static_cast<uint32_t>(index);
}
inline constexpr uint16_t resFileNum(uint32_t id) { return static_cast<uint16_t>((id >> 16) & 0x7FFFu); }
inline constexpr uint16_t resIndex(uint32_t id) { return static_cast<uint16_t>(id & 0xFFFFu); }

class ResourceManager {
public:
    static constexpr int MAX_RES_FILES = 20;

    bool init(const Vfs* vfs);

    // Load resource bytes (cached in memory)
    const std::vector<uint8_t>* get(uint32_t resId);
    const std::vector<uint8_t>* get(uint16_t fileNum, uint16_t index) {
        return get(makeResId(fileNum, index));
    }

    // Convenience: get null-terminated CP437 string from RES.000
    std::string getString(uint16_t index);

    uint32_t entryCount(uint16_t fileNum) const;
    void clearCache();

private:
    struct Archive {
        bool present = false;
        std::string filename;
        uint32_t count = 0;
        uint64_t fileSize = 0;
        std::vector<uint32_t> offsets; // size = count + 1 (or count for RES.000)
    };

    const Vfs* vfs_ = nullptr;
    Archive archives_[MAX_RES_FILES];
    std::unordered_map<uint32_t, std::vector<uint8_t>> cache_;
};
