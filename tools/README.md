# Anvil of Dawn — Asset Extraction & Packing Tools

Pure Python 3 scripts (zero external Python package dependencies) to **extract** assets from `data/DATA/` + `data/Anvil.dat` (ISO 9660) and **pack** modified/translated assets back into the original game formats.

## Extraction Scripts

| Script | Extracts | Output Format |
|---|---|---|
| `extract_all.py` | Everything (or `--only sprites audio music videos text`) | Full asset tree in `extracted/` |
| `extract_sprites.py` | `RES.001`–`RES.006` (`D3GR`: UI, fonts, cursors, scenes, monsters, walls, portraits, items) | 8-bit indexed `.png` + `manifest.json` |
| `extract_audio.py` | `RES.007` (4,158 speech clips) & `RES.009` (504 SFX clips) | 11025 Hz 8-bit mono `.wav` |
| `extract_music.py` | `RES.008` (68 `HMIMIDIP013195` HMP tracks: FM/OPL + General MIDI) | Standard MIDI `.mid` (optional raw `.hmp`) |
| `extract_videos.py` | All 282 `.DFA` (`DFIA`) animations + 73 `.ACT` audio/subtitle scripts | `.mp4` (via `ffmpeg`) or `.png` sequences + `.act.json` |
| `extract_text_scripts.py` | `RES.000` (2,949 strings, 120 anim scripts, 53 dialogue scripts), `CREDITS.TXT`, `ANVIL.DAT`, `LEVELS.DAT` (32 levels) + `AOD99.LVL` | `.json`, `.txt`, and 256×256 top-down level map `.png`s |

## Packing Scripts

| Script | Packs | Output Format |
|---|---|---|
| `pack_all.py` | All categories (or `--only text sprites audio music videos`) | Repacked files in `--out` (preserving untouched entries from `--base-data`) |
| `pack_text_scripts.py` | `strings.json`, `anim_scripts.json`, `dialogue_scripts.json`, `anvil_dat.json`, `levels/*.json` | `RES.000`, `ANVIL.DAT`, `LEVELS.DAT`, `AOD99.LVL` |
| `pack_sprites.py` | Indexed `.png`s + `manifest.json` | `RES.001`–`RES.006` (`D3GR` containers) |
| `pack_audio.py` | `.wav` files (auto-converts to 8-bit unsigned mono) | `RES.007` (speech), `RES.009` (SFX) |
| `pack_music.py` | `.mid` (converted to `HMIMIDIP013195` HMP) or `.hmp` | `RES.008` |
| `pack_videos.py` | `*_frames/*.png` and `*.act.json` | `.DFA` (`DFIA`) and `.ACT` |

## Quick Examples

```bash
# Extract all assets
python3 tools/extract_all.py --data data --out extracted

# Repack translated text into a separate ./data-fr/DATA/ folder (without modifying ./data)
python3 tools/pack_text_scripts.py --in data-fr/extracted/scripts --out data-fr/DATA --base-data data --res000-only

# Repack all modified categories
python3 tools/pack_all.py --in extracted --out data-mod/DATA --base-data data
```
