#pragma once
#include <string>
#include <unordered_map>
#include <vector>

// Clean externalized localization manager for all hardcoded engine/UI strings.
// Loads locale/en.json, then optional locale/<lang>.json and <dataDir>/locale.json.
// Automatically maps UTF-8 accented characters to CP437 bytes for the DOS bitmap fonts.
class Loc {
public:
    bool loadFile(const std::string& path);
    void init(const std::string& dataDir, const std::string& lang = "");

    std::string tr(const std::string& key, const std::string& fallback = "") const;

    // Positional placeholder formatting: "{0}", "{1}", "{2}"
    std::string fmt(const std::string& key, const std::vector<std::string>& args,
                    const std::string& fallback = "") const;

    static std::string utf8ToCp437(const std::string& utf8);

private:
    std::unordered_map<std::string, std::string> strings_;
};
