#include "vfs.h"
#include "binary_io.h"
#include <algorithm>
#include <cctype>
#include <cstring>

using binio::u32le;

namespace {

std::string toUpper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string baseName(const std::string& path) {
    size_t pos = path.find_last_of("/\\");
    return (pos == std::string::npos) ? path : path.substr(pos + 1);
}

void onLocalFileFound(void* userdata, const char* fullPath, const char* fileName, uint64_t /*sizeBytes*/) {
    auto* map = static_cast<std::unordered_map<std::string, std::string>*>(userdata);
    (*map)[toUpper(fileName)] = fullPath;
}

} // namespace

Vfs::~Vfs() {
    if (_isoFile) {
        sysFileClose(_isoFile);
        _isoFile = nullptr;
    }
}

bool Vfs::init(const std::string& dataDir) {
    _dataDir = dataDir;
    _localFiles.clear();
    _isoFiles.clear();
    if (_isoFile) {
        sysFileClose(_isoFile);
        _isoFile = nullptr;
    }

    // Index local files: data/ first, then data/DATA/ (DATA/ takes priority over root)
    sysDirEnumerateFiles(dataDir.c_str(), onLocalFileFound, &_localFiles);
    sysDirEnumerateFiles((dataDir + "/DATA").c_str(), onLocalFileFound, &_localFiles);
    sysDirEnumerateFiles((dataDir + "/data").c_str(), onLocalFileFound, &_localFiles);

    // Look for Anvil.dat ISO image
    auto it = _localFiles.find("ANVIL.DAT");
    if (it != _localFiles.end()) {
        // Check if it's an ISO 9660 image (CD001 at sector 16, offset 0x8001)
        SysFile* f = sysFileOpen(it->second.c_str(), SysFileMode::Read);
        if (f) {
            uint8_t sig[5] = {};
            if (sysFileSeek(f, 16LL * 2048LL + 1, SysSeekOrigin::Set) &&
                sysFileRead(f, sig, 5) == 5 &&
                std::memcmp(sig, "CD001", 5) == 0) {
                sysFileClose(f);
                // Remove ANVIL.DAT from _localFiles so ANVIL/DATA/ANVIL.DAT inside the ISO is used
                std::string iso = it->second;
                _localFiles.erase(it);
                indexIso(iso);
            } else {
                sysFileClose(f);
            }
        }
    }

    return !_localFiles.empty() || !_isoFiles.empty();
}

bool Vfs::indexIso(const std::string& isoPath) {
    _isoPath = isoPath;
    _isoFile = sysFileOpen(isoPath.c_str(), SysFileMode::Read);
    if (!_isoFile) return false;

    uint8_t pvd[2048];
    if (!sysFileSeek(_isoFile, 16LL * 2048LL, SysSeekOrigin::Set)) return false;
    if (sysFileRead(_isoFile, pvd, sizeof(pvd)) != sizeof(pvd)) return false;
    if (pvd[0] != 1 || std::memcmp(pvd + 1, "CD001", 5) != 0) return false;

    // Root directory record is at offset 156 in Primary Volume Descriptor
    const uint8_t* root = pvd + 156;
    uint32_t rootLba = u32le(root + 2);
    uint32_t rootSize = u32le(root + 10);
    parseIsoDir(rootLba, rootSize, "");
    return true;
}

void Vfs::parseIsoDir(uint32_t lba, uint32_t size, const std::string& prefix) {
    if (!_isoFile || size == 0) return;
    std::vector<uint8_t> buf(size);
    if (!sysFileSeek(_isoFile, static_cast<int64_t>(static_cast<uint64_t>(lba) * 2048ULL), SysSeekOrigin::Set)) return;
    if (sysFileRead(_isoFile, buf.data(), size) != size) return;

    size_t pos = 0;
    while (pos < size) {
        uint8_t recLen = buf[pos];
        if (recLen == 0) {
            pos = ((pos / 2048) + 1) * 2048;
            continue;
        }
        if (pos + recLen > size) break;

        uint32_t extLba = u32le(buf.data() + pos + 2);
        uint32_t extSize = u32le(buf.data() + pos + 10);
        uint8_t flags = buf[pos + 25];
        uint8_t idLen = buf[pos + 32];
        if (idLen > 0 && pos + 33 + idLen <= size) {
            if (!(idLen == 1 && (buf[pos + 33] == 0 || buf[pos + 33] == 1))) {
                std::string name(reinterpret_cast<const char*>(buf.data() + pos + 33), idLen);
                auto semi = name.find(';');
                if (semi != std::string::npos) name.resize(semi);
                if (!name.empty() && name.back() == '.') name.pop_back();
                std::string upName = toUpper(name);
                if (flags & 0x02) {
                    parseIsoDir(extLba, extSize, prefix.empty() ? upName : (prefix + "/" + upName));
                } else {
                    if (prefix == "ANVIL/DATA" || _isoFiles.find(upName) == _isoFiles.end()) {
                        _isoFiles[upName] = IsoEntry{extLba, extSize};
                    }
                }
            }
        }
        pos += recLen;
    }
}

bool Vfs::findLocalPath(const std::string& upperName, std::string& outPath) const {
    auto it = _localFiles.find(upperName);
    if (it != _localFiles.end()) {
        outPath = it->second;
        return true;
    }
    return false;
}

bool Vfs::exists(const std::string& filename) const {
    std::string up = toUpper(baseName(filename));
    return _localFiles.count(up) > 0 || _isoFiles.count(up) > 0;
}

bool Vfs::getFileSize(const std::string& filename, uint64_t& outSize) const {
    std::string up = toUpper(baseName(filename));
    std::string localPath;
    if (findLocalPath(up, localPath)) {
        return sysFileSize(localPath.c_str(), outSize);
    }
    auto it = _isoFiles.find(up);
    if (it != _isoFiles.end()) {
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
    std::string up = toUpper(baseName(filename));
    std::string localPath;
    if (findLocalPath(up, localPath)) {
        SysFile* f = sysFileOpen(localPath.c_str(), SysFileMode::Read);
        if (!f) return false;
        bool ok = sysFileSeek(f, static_cast<int64_t>(offset), SysSeekOrigin::Set) &&
                  (sysFileRead(f, dst, len) == len);
        sysFileClose(f);
        return ok;
    }
    auto it = _isoFiles.find(up);
    if (it != _isoFiles.end() && _isoFile) {
        if (offset + len > it->second.size) return false;
        int64_t absOff = static_cast<int64_t>(static_cast<uint64_t>(it->second.lba) * 2048ULL + offset);
        if (!sysFileSeek(_isoFile, absOff, SysSeekOrigin::Set)) return false;
        return sysFileRead(_isoFile, dst, len) == len;
    }
    return false;
}
