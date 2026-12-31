#pragma once
#include <cstdint>

namespace aod {

// Resource archive indices (RES.000 .. RES.009)
static constexpr uint8_t RES_TEXT    = 0;
static constexpr uint8_t RES_UI      = 1;
static constexpr uint8_t RES_OVERWLD = 2;
static constexpr uint8_t RES_SPRITES = 3;
static constexpr uint8_t RES_WALLS   = 4;
static constexpr uint8_t RES_FX      = 5;
static constexpr uint8_t RES_ITEMS   = 6;
static constexpr uint8_t RES_SPEECH  = 7;
static constexpr uint8_t RES_MUSIC   = 8;
static constexpr uint8_t RES_SFX     = 9;

// RES.001 UI asset indices
static constexpr uint16_t UI_FONT_GOLD         = 0;
static constexpr uint16_t UI_FONT_BLUE         = 1;
static constexpr uint16_t UI_FONT_SMALL        = 2;
static constexpr uint16_t UI_FONT_WHITE        = 3;
static constexpr uint16_t UI_FONT_ORANGE       = 4;
static constexpr uint16_t UI_FONT_SCROLL       = 5;
static constexpr uint16_t UI_CURSOR_DEFAULT    = 8;
static constexpr uint16_t UI_CURSOR_POINTER    = 13;
static constexpr uint16_t UI_CURSOR_HAND       = 15;
static constexpr uint16_t UI_CURSOR_INTRO      = 16;
static constexpr uint16_t UI_PALETTE_GAME      = 25;
static constexpr uint16_t UI_LEVELUP_BG        = 31;
static constexpr uint16_t UI_LEVELUP_ORB       = 34;
static constexpr uint16_t UI_INVENTORY_BG      = 62;
static constexpr uint16_t UI_PARCHMENT_BG      = 83;
static constexpr uint16_t UI_SPELLBOOK_BG      = 84;
static constexpr uint16_t UI_PORTRAIT_HEALTHY  = 86;
static constexpr uint16_t UI_PORTRAIT_WOUNDED  = 131;
static constexpr uint16_t UI_SAVELOAD_BG       = 198;
static constexpr uint16_t UI_FONT_SAVE_SEL     = 199;
static constexpr uint16_t UI_FONT_SAVE_NORM    = 200;
static constexpr uint16_t UI_OPTIONS_BG        = 201;
static constexpr uint16_t UI_TITLE_MENU_BG     = 202;
static constexpr uint16_t UI_SCROLL_ILLUST     = 223;
static constexpr uint16_t UI_FONT_SUBTITLE     = 226;
static constexpr uint16_t UI_FONT_PLAQUE       = 227;
static constexpr uint16_t UI_PLAQUE_BG         = 228;

// RES.003 sprite bases & special prop IDs
static constexpr uint16_t NPC_RES_BASE         = 0x0032;
static constexpr uint16_t PROP_RES_BASE        = 0x006D;
static constexpr uint16_t PROP_CHEST_FIRST     = 0x0070;
static constexpr uint16_t PROP_CHEST_LAST      = 0x0074;
static constexpr uint16_t PROP_TORCH_FIRST     = 0x0089;
static constexpr uint16_t PROP_TORCH_LAST      = 0x008C;
static constexpr uint16_t PROP_SHRINE_ELEM     = 0x0096;
static constexpr uint16_t PROP_FOUNTAIN_MANA   = 0x009E;
static constexpr uint16_t PROP_FOUNTAIN_HEAL   = 0x009F;
static constexpr uint16_t PROP_PROJ_BASE       = 0x00F4;

// RES.000 script & text bases
static constexpr uint16_t MONSTER_SCRIPT_BASE  = 2;
static constexpr uint16_t NPC_SCRIPT_BASE      = 52;
static constexpr uint16_t LORE_SCROLL_STR_BASE = 0x017A;
static constexpr uint16_t PLAQUE_STR_FIRST     = 0x01CC;
static constexpr uint16_t PLAQUE_STR_LAST      = 0x01E4;
static constexpr uint16_t ITEM_EXAM_STR_BASE   = 0x03F8;

// RES.006 item & HUD icon bases
static constexpr uint16_t HUD_WEAPON_ICON_BASE = 0x0022;
static constexpr uint16_t ITEM_RES_BASE        = 0x011D;

// RES.009 sound effect IDs
static constexpr uint16_t SFX_UI_CLICK         = 1;
static constexpr uint16_t SFX_ITEM_PICKUP      = 2;
static constexpr uint16_t SFX_CHEST_OPEN       = 288;
static constexpr uint16_t SFX_DOOR_SLIDE       = 307;
static constexpr uint16_t SFX_PEDESTAL         = 308;
static constexpr uint16_t SFX_SHRINE           = 389;
static constexpr uint16_t SFX_MELEE_SWING      = 398;

// RES.008 music track constants
static constexpr uint16_t MUSIC_GM_OFFSET      = 34;
static constexpr uint16_t MUSIC_TITLE_THEME    = 57;

// Dungeon map, direction, and renderer constants
static constexpr int      MAP_MASK             = 63;
static constexpr int      DIR_MASK             = 3;
static constexpr int      SHADE_IDENTITY       = 7;
static constexpr int      SHADE_GRAYSCALE      = 8;
static constexpr int32_t  FP16_ONE             = 0x10000;

// Save/Load binary format tags
static constexpr uint32_t SAVE_MAGIC_V1        = 0x414F4453u; // "AODS"
static constexpr uint32_t SAVE_MAGIC_V2        = 0x414F4432u; // "AOD2"
static constexpr uint32_t SAVE_TAG_LEVELS      = 0x4C564C31u; // "LVL1"
static constexpr uint32_t SAVE_TAG_NOTES       = 0x4E4F5431u; // "NOT1"

// Options bitmask flags (ANVIL.EXE 0x812ec)
static constexpr uint32_t OPT_ICON_SLIDE       = 0x02u;
static constexpr uint32_t OPT_MAP_PRINTER      = 0x04u;
static constexpr uint32_t OPT_SHOW_HANDS       = 0x08u;
static constexpr uint32_t OPT_SHOW_SPELLS      = 0x10u;
static constexpr uint32_t OPT_SHOW_AUTOMAP     = 0x20u;
static constexpr uint32_t OPT_VOICES           = 0x40u;
static constexpr uint32_t OPT_SUBTITLES        = 0x80u;

} // namespace aod
