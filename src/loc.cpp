#include "loc.h"
#include "sys/sys.h"
#include <cstdio>

std::string Loc::utf8ToCp437(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            uint32_t cp = ((c & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
            ++i;
            switch (cp) {
                case 0x00C7: out.push_back(static_cast<char>(0x80)); break; // Ç
                case 0x00FC: out.push_back(static_cast<char>(0x81)); break; // ü
                case 0x00E9: out.push_back(static_cast<char>(0x82)); break; // é
                case 0x00E2: out.push_back(static_cast<char>(0x83)); break; // â
                case 0x00E4: out.push_back(static_cast<char>(0x84)); break; // ä
                case 0x00E0: out.push_back(static_cast<char>(0x85)); break; // à
                case 0x00E7: out.push_back(static_cast<char>(0x87)); break; // ç
                case 0x00EA: out.push_back(static_cast<char>(0x88)); break; // ê
                case 0x00EB: out.push_back(static_cast<char>(0x89)); break; // ë
                case 0x00E8: out.push_back(static_cast<char>(0x8A)); break; // è
                case 0x00EF: out.push_back(static_cast<char>(0x8B)); break; // ï
                case 0x00EE: out.push_back(static_cast<char>(0x8C)); break; // î
                case 0x00C9: out.push_back(static_cast<char>(0x90)); break; // É
                case 0x00F4: out.push_back(static_cast<char>(0x93)); break; // ô
                case 0x00F6: out.push_back(static_cast<char>(0x94)); break; // ö
                case 0x00FB: out.push_back(static_cast<char>(0x96)); break; // û
                case 0x00F9: out.push_back(static_cast<char>(0x97)); break; // ù
                case 0x00C0: case 0x00C2: out.push_back('A'); break;
                case 0x00C8: case 0x00CA: case 0x00CB: out.push_back('E'); break;
                case 0x00CE: case 0x00CF: out.push_back('I'); break;
                case 0x00D4: out.push_back('O'); break;
                case 0x00D9: case 0x00DB: out.push_back('U'); break;
                default: out.push_back('?'); break;
            }
        } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            i += 2;
            out.push_back('-');
        }
    }
    return out;
}

static bool parseJsonString(const std::string& src, size_t& pos, std::string& out) {
    if (pos >= src.size() || src[pos] != '"') return false;
    ++pos;
    out.clear();
    while (pos < src.size()) {
        char c = src[pos++];
        if (c == '"') return true;
        if (c == '\\' && pos < src.size()) {
            char esc = src[pos++];
            switch (esc) {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case 'n':  out.push_back('\n'); break;
                case 't':  out.push_back('\t'); break;
                default:   out.push_back(esc); break;
            }
        } else {
            out.push_back(c);
        }
    }
    return false;
}

bool Loc::loadFile(const std::string& path) {
    uint64_t sz = 0;
    if (!sysFileSize(path.c_str(), sz) || sz == 0) return false;
    SysFile* f = sysFileOpen(path.c_str(), SysFileMode::Read);
    if (!f) return false;
    std::string src(static_cast<size_t>(sz), '\0');
    size_t got = sysFileRead(f, &src[0], static_cast<size_t>(sz));
    sysFileClose(f);
    src.resize(got);

    size_t pos = 0;
    auto skipWs = [&]() {
        while (pos < src.size() && (src[pos] == ' ' || src[pos] == '\t' || src[pos] == '\r' || src[pos] == '\n' || src[pos] == ',' || src[pos] == '{' || src[pos] == '}')) {
            ++pos;
        }
    };

    while (pos < src.size()) {
        skipWs();
        if (pos >= src.size()) break;
        std::string key, val;
        if (!parseJsonString(src, pos, key)) break;
        skipWs();
        if (pos >= src.size() || src[pos] != ':') break;
        ++pos;
        skipWs();
        if (!parseJsonString(src, pos, val)) break;
        _strings[key] = utf8ToCp437(val);
    }
    return true;
}

void Loc::init(const std::string& dataDir, const std::string& lang) {
    _strings.clear();
    // 1. Base English locale
    loadFile("locale/en.json");
    // 2. Explicit language override (--lang fr)
    if (!lang.empty() && lang != "en") {
        loadFile("locale/" + lang + ".json");
    }
    // 3. Auto-load <dataDir>/locale.json if present (e.g. data-fr/locale.json)
    loadFile(dataDir + "/locale.json");
}

std::string Loc::tr(const std::string& key, const std::string& fallback) const {
    auto it = _strings.find(key);
    if (it != _strings.end()) return it->second;
    return fallback.empty() ? key : fallback;
}

std::string Loc::fmt(const std::string& key, const std::vector<std::string>& args,
                     const std::string& fallback) const {
    std::string s = tr(key, fallback);
    for (size_t i = 0; i < args.size(); ++i) {
        std::string tok = "{" + std::to_string(i) + "}";
        size_t p = 0;
        while ((p = s.find(tok, p)) != std::string::npos) {
            s.replace(p, tok.size(), args[i]);
            p += args[i].size();
        }
    }
    return s;
}
