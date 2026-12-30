# Anvil of Dawn — Native SDL2 Engine

A native cross-platform (macOS / Linux / Windows) C++17 + SDL2 reimplementation of the 1995 DOS RPG **Anvil of Dawn**, reverse-engineered from `ANVIL.EXE` (Watcom C/C++32 DOS/4GW LE executable).

## Features
- **Direct Original Data Support (No Extraction Needed):** Built-in ISO 9660 reader (`src/vfs.cpp`) reads `data/Anvil.dat` directly alongside local overrides in `data/DATA/`.
- **Resource Manager (`src/res.cpp`):** Loads all 10 `RES.000`–`RES.009` archives (strings, scripts, graphics, monsters, tilesets, UI, items, voices, music, SFX).
- **`D3GR` Graphics & Font Engine (`src/d3gr.cpp`, `src/video.cpp`):** Full 16-bit word LZSS decompression, 6-bit VGA palettes, brightness/gamma, 13-level distance/fog/tint shade tables, bitmap fonts, and 4:3 CRT aspect-ratio scaling.
- **`.DFA` / `.ACT` Cutscene Player (`src/dfa.cpp`):** Decodes all 9 `DFIA` video chunk codecs (palette, raw, LZSS, `FLI_LC`, `FLI_SS2`, word skip+copy, 2-bit-tag LZSS+skip, solid fill) with synchronized `.ACT` voices, SFX, music, and subtitles.
- **3D Perspective Dungeon Renderer (`src/renderer.cpp`, `src/renderer_tables.h`):** Uses the exact frustum, occlusion, wall-slice, and scaling tables extracted from `ANVIL.EXE` to render all 32 levels in `LEVELS.DAT` plus `AOD99.LVL`.
- **Native SDL2 Audio (`src/audio.cpp`):** 8-channel 11025 Hz 8-bit PCM mixer (`RES.007` speech & `RES.009` SFX) + built-in `HMIMIDIP013195` (HMP) MIDI parser and polyphonic synthesizer (`RES.008` music).
- **Gameplay:** Intro cutscenes, title menu, 5-champion selection, smooth step movement, doors/switches/chests/teleporters/stairs, melee combat, spells, monster AI, automap, inventory, encounters, overworld (`ANVIL.DAT`), and quick save/load.

## Building

Requires CMake 3.16+, a C++17 compiler, and SDL2 (`brew install sdl2` on macOS, `apt install libsdl2-dev` on Ubuntu/Debian, or vcpkg/MSYS2 on Windows).

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

## Running

```bash
./build/anvil_of_dawn --data data
```

CLI options:
- `--data <dir>` — Path to the game `data` folder (default: `data`)
- `--skip-intro` — Skip opening `.DFA` cutscenes and go straight to the title menu
- `--level <0..31|99>` — Jump directly into a dungeon level
- `--self-test` — Run automated asset/decoder/renderer verification and exit

## Controls
- **Move:** `W/A/S/D` or Arrow keys (`Q` strafe left)
- **Attack:** `Space` or Left Click in viewport
- **Cast Spell:** `F` or Right Click (`1` Heal, `2` Firebolt, `3` Lightning)
- **Interact (Doors / Items / Switches / NPCs / Stairs):** `E`
- **Automap:** `M` or `Tab`
- **Inventory / Character Sheet:** `I` (`U` to use item)
- **Overworld (`ANVIL.DAT`):** `O`
- **Switch Dungeon Level:** `[` / `]`
- **Quick Save / Load:** `F5` / `F9`
- **Fullscreen:** `F11` or `Alt+Enter`
- **Mute Audio:** `Ctrl+N`
