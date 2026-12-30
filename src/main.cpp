#include "game.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

static void printUsage(const char* argv0) {
    std::printf(
        "Anvil of Dawn — Native SDL2 Reimplementation\n"
        "Usage: %s [options]\n"
        "  --data <dir>      Path to game data directory (default: data)\n"
        "  --lang <code>     UI language override (e.g. en, fr; auto-loads <data>/locale.json)\n"
        "  --skip-intro      Skip opening DFA cutscenes\n"
        "  --level <0..31|99> Start directly in a dungeon level\n"
        "  --self-test       Run automated asset/renderer verification and exit\n"
        "  --help            Show this help message\n",
        argv0
    );
}

int main(int argc, char** argv) {
    std::srand(static_cast<unsigned>(std::time(nullptr)));

    std::string dataDir = "data";
    std::string lang;
    std::string dumpDir;
    bool skipIntro = false;
    bool selfTest = false;
    int startLevel = -1;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--data") == 0 && i + 1 < argc) {
            dataDir = argv[++i];
        } else if (std::strcmp(argv[i], "--lang") == 0 && i + 1 < argc) {
            lang = argv[++i];
        } else if (std::strcmp(argv[i], "--dump-dir") == 0 && i + 1 < argc) {
            dumpDir = argv[++i];
        } else if (std::strcmp(argv[i], "--skip-intro") == 0) {
            skipIntro = true;
        } else if (std::strcmp(argv[i], "--self-test") == 0) {
            selfTest = true;
            skipIntro = true;
        } else if (std::strcmp(argv[i], "--level") == 0 && i + 1 < argc) {
            startLevel = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            printUsage(argv[0]);
            return 0;
        }
    }

    Game game;
    if (!game.init(dataDir, skipIntro, startLevel, lang)) {
        return 1;
    }

    if (selfTest) {
        bool ok = game.runSelfTest(dumpDir);
        std::printf("[SelfTest] Result: %s\n", ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }

    game.run();
    return 0;
}
