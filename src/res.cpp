#include "res.h"
#include <cstdio>
#include <cstring>

static uint32_t u32le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool ResourceManager::init(const Vfs* vfs) {
    vfs_ = vfs;
    cache_.clear();
    int loaded = 0;

    for (int i = 0; i < MAX_RES_FILES; ++i) {
        auto& a = archives_[i];
        a = Archive{};
        char buf[32];
        std::snprintf(buf, sizeof(buf), "RES.%03d", i);
        a.filename = buf;

        if (!vfs_->getFileSize(a.filename, a.fileSize) || a.fileSize < 8) {
            continue;
        }

        uint8_t hdr[4];
        if (!vfs_->readFileSlice(a.filename, 0, 4, hdr)) continue;
        a.count = u32le(hdr);
        if (a.count == 0 || a.count > 100000) continue;

        // Read first offset to check if table has count or count+1 entries (RES.000 has count entries)
        uint8_t firstOffBytes[4];
        if (!vfs_->readFileSlice(a.filename, 4, 4, firstOffBytes)) continue;
        uint32_t firstOff = u32le(firstOffBytes);

        uint32_t numOffsets = (firstOff == 4 + (a.count + 1) * 4) ? (a.count + 1) : a.count;
        std::vector<uint8_t> raw(numOffsets * 4);
        if (!vfs_->readFileSlice(a.filename, 4, raw.size(), raw.data())) continue;

        a.offsets.resize(numOffsets);
        for (uint32_t j = 0; j < numOffsets; ++j) {
            a.offsets[j] = u32le(raw.data() + j * 4);
        }
        // If no trailing EOF sentinel (RES.000), append fileSize so offsets[i+1] always works
        if (numOffsets == a.count) {
            a.offsets.push_back(static_cast<uint32_t>(a.fileSize));
        }
        a.present = true;
        ++loaded;
    }
    return loaded > 0;
}

uint32_t ResourceManager::entryCount(uint16_t fileNum) const {
    if (fileNum >= MAX_RES_FILES || !archives_[fileNum].present) return 0;
    return archives_[fileNum].count;
}

const std::vector<uint8_t>* ResourceManager::get(uint32_t resId) {
    auto it = cache_.find(resId);
    if (it != cache_.end()) return &it->second;

    uint16_t fnum = resFileNum(resId);
    uint16_t idx = resIndex(resId);
    if (fnum >= MAX_RES_FILES || !archives_[fnum].present) return nullptr;
    const auto& a = archives_[fnum];
    if (idx >= a.count || idx + 1 >= a.offsets.size()) return nullptr;

    uint32_t start = a.offsets[idx];
    uint32_t end = a.offsets[idx + 1];
    if (end < start || end > a.fileSize) return nullptr;

    std::vector<uint8_t> data(end - start);
    if (!data.empty()) {
        if (!vfs_->readFileSlice(a.filename, start, data.size(), data.data())) {
            return nullptr;
        }
    }
    auto [inserted, _] = cache_.emplace(resId, std::move(data));
    return &inserted->second;
}

std::string ResourceManager::getString(uint16_t index) {
    const auto* data = get(0, index);
    if (!data || data->empty()) return {};
    size_t len = 0;
    while (len < data->size() && (*data)[len] != 0) ++len;
    return std::string(reinterpret_cast<const char*>(data->data()), len);
}

void ResourceManager::clearCache() {
    cache_.clear();
}
