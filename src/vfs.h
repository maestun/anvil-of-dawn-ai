#pragma once
#include "sys/sys.h"
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

// Virtual File System for Anvil of Dawn:
// Searches local data/DATA/ first, then data/, then the ISO 9660 CD image (data/Anvil.dat -> ANVIL/DATA/ and ANVIL/).
// Case-insensitive lookup, matching DOS semantics.
class Vfs {
public:
    struct IsoEntry {
        uint32_t lba;
        uint32_t size;
    };

    Vfs() = default;
    ~Vfs();

    bool init(const std::string& dataDir);

    // Read an entire file into memory (case-insensitive filename, e.g. "RES.001", "LEVELS.DAT", "01CZZ.DFA")
    bool readFile(const std::string& filename, std::vector<uint8_t>& out) const;

    // Read a slice of a file (for large archives like RES.007 or streaming DFA)
    bool readFileSlice(const std::string& filename, uint64_t offset, size_t len, uint8_t* dst) const;

    // Get file size (returns false if not found)
    bool getFileSize(const std::string& filename, uint64_t& outSize) const;

    bool exists(const std::string& filename) const;

    const std::string& dataDir() const { return _dataDir; }

private:
    bool indexIso(const std::string& isoPath);
    void parseIsoDir(uint32_t lba, uint32_t size, const std::string& prefix);
    bool findLocalPath(const std::string& upperName, std::string& outPath) const;

    std::string _dataDir;
    std::string _isoPath;
    SysFile* _isoFile = nullptr;
    std::unordered_map<std::string, std::string> _localFiles; // UPPER_BASENAME -> full path
    std::unordered_map<std::string, IsoEntry> _isoFiles;      // UPPER_BASENAME -> ISO LBA/size
};
