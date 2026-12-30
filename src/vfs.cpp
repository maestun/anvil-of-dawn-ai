#include "vfs.h"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>

namespace fs = std::filesystem;

static std::string toUpper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

static uint32_t readU32LE(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

Vfs::~Vfs() {
    if (isoFile_) {
        std::fclose(isoFile_);
        isoFile_ = nullptr;
    }
}

bool Vfs::init(const std::string& dataDir) {
    dataDir_ = dataDir;
    localFiles_.clear();
    isoFiles_.clear();

    // Index local files: data/ first, then data/DATA/ (DATA/ takes priority over root)
    auto scanDir = [&](const fs::path& dir) {
        std::error_code ec;
        if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) return;
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            if (entry.is_regular_file(ec)) {
                std::string name = toUpper(entry.path().filename().string());
                localFiles_[name] = entry.path().string();
            }
        }
    };

    scanDir(fs::path(dataDir));
    scanDir(fs::path(dataDir) / "DATA");
    scanDir(fs::path(dataDir) / "data");

    // Look for Anvil.dat ISO image
    auto it = localFiles_.find("ANVIL.DAT");
    if (it != localFiles_.end()) {
        // Check if it's an ISO 9660 image (CD001 at sector 16, offset 0x8001)
        FILE* f = std::fopen(it->second.c_str(), "rb");
        if (f) {
            uint8_t sig[5] = {};
            if (std::fseek(f, 16 * 2048 + 1, SEEK_SET) == 0 && std::fread(sig, 1, 5, f) == 5 &&
                std::memcmp(sig, "CD001", 5) == 0) {
                std::fclose(f);
                // Remove ANVIL.DAT from localFiles_ so ANVIL/DATA/ANVIL.DAT inside the ISO is used!
                std::string iso = it->second;
                localFiles_.erase(it);
                indexIso(iso);
            } else {
                std::fclose(f);
            }
        }
    }

    return !localFiles_.empty() || !isoFiles_.empty();
}

bool Vfs::indexIso(const std::string& isoPath) {
    isoPath_ = isoPath;
    isoFile_ = std::fopen(isoPath.c_str(), "rb");
    if (!isoFile_) return false;

    uint8_t pvd[2048];
    if (std::fseek(isoFile_, 16 * 2048, SEEK_SET) != 0) return false;
    if (std::fread(pvd, 1, 2048, isoFile_) != 2048) return false;
    if (pvd[0] != 1 || std::memcmp(pvd + 1, "CD001", 5) != 0) return false;

    // Root directory record is at offset 156 in Primary Volume Descriptor
    const uint8_t* root = pvd + 156;
    uint32_t rootLba = readU32LE(root + 2);
    uint32_t rootSize = readU32LE(root + 10);
    parseIsoDir(rootLba, rootSize, "");
    return true;
}

void Vfs::parseIsoDir(uint32_t lba, uint32_t size, const std::string& prefix) {
    if (!isoFile_ || size == 0) return;
    std::vector<uint8_t> buf(size);
    if (std::fseek(isoFile_, static_cast<long>(static_cast<uint64_t>(lba) * 2048ULL), SEEK_SET) != 0) return;
    if (std::fread(buf.data(), 1, size, isoFile_) != size) return;

    size_t pos = 0;
    while (pos < size) {
        uint8_t recLen = buf[pos];
        if (recLen == 0) {
            // Advance to next 2048-byte sector boundary
            pos = ((pos / 2048) + 1) * 2048;
            continue;
        }
        if (pos + recLen > size) break;

        uint32_t extLba = readU32LE(buf.data() + pos + 2);
        uint32_t extSize = readU32LE(buf.data() + pos + 10);
        uint8_t flags = buf[pos + 25];
        uint8_t idLen = buf[pos + 32];
        if (idLen > 0 && pos + 33 + idLen <= size) {
            // Skip '.' (0x00) and '..' (0x01)
            if (!(idLen == 1 && (buf[pos + 33] == 0 || buf[pos + 33] == 1))) {
                std::string name(reinterpret_cast<const char*>(buf.data() + pos + 33), idLen);
                // Strip ISO version suffix ";1"
                auto semi = name.find(';');
                if (semi != std::string::npos) name.resize(semi);
                // Strip trailing dot if no extension
                if (!name.empty() && name.back() == '.') name.pop_back();
                std::string upName = toUpper(name);
                if (flags & 0x02) {
                    // Directory
                    parseIsoDir(extLba, extSize, prefix.empty() ? upName : (prefix + "/" + upName));
                } else {
                    // Prefer ANVIL/DATA/ files over root duplicates
                    if (prefix == "ANVIL/DATA" || isoFiles_.find(upName) == isoFiles_.end()) {
                        isoFiles_[upName] = IsoEntry{extLba, extSize};
                    }
                }
            }
        }
        pos += recLen;
    }
}

bool Vfs::findLocalPath(const std::string& upperName, std::string& outPath) const {
    auto it = localFiles_.find(upperName);
    if (it != localFiles_.end()) {
        outPath = it->second;
        return true;
    }
    return false;
}

bool Vfs::exists(const std::string& filename) const {
    std::string up = toUpper(fs::path(filename).filename().string());
    return localFiles_.count(up) > 0 || isoFiles_.count(up) > 0;
}

bool Vfs::getFileSize(const std::string& filename, uint64_t& outSize) const {
    std::string up = toUpper(fs::path(filename).filename().string());
    std::string localPath;
    if (findLocalPath(up, localPath)) {
        std::error_code ec;
        outSize = fs::file_size(localPath, ec);
        return !ec;
    }
    auto it = isoFiles_.find(up);
    if (it != isoFiles_.end()) {
        outSize = it->second.size;
        return true;
    }
    return false;
}

bool Vfs::readFile(const std::string& filename, std::vector<uint8_t>& out) const {
    uint64_t sz = 0;
    if (!getFileSize(filename, sz)) return false;
    out.resize(static_cast<size_t>(sz));
    if (sz == 0) return true;
    return readFileSlice(filename, 0, static_cast<size_t>(sz), out.data());
}

bool Vfs::readFileSlice(const std::string& filename, uint64_t offset, size_t len, uint8_t* dst) const {
    std::string up = toUpper(fs::path(filename).filename().string());
    std::string localPath;
    if (findLocalPath(up, localPath)) {
        FILE* f = std::fopen(localPath.c_str(), "rb");
        if (!f) return false;
        bool ok = (std::fseek(f, static_cast<long>(offset), SEEK_SET) == 0) &&
                  (std::fread(dst, 1, len, f) == len);
        std::fclose(f);
        return ok;
    }
    auto it = isoFiles_.find(up);
    if (it != isoFiles_.end() && isoFile_) {
        if (offset + len > it->second.size) return false;
        uint64_t absOff = static_cast<uint64_t>(it->second.lba) * 2048ULL + offset;
        if (std::fseek(isoFile_, static_cast<long>(absOff), SEEK_SET) != 0) return false;
        return std::fread(dst, 1, len, isoFile_) == len;
    }
    return false;
}
