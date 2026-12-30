#include "renderer.h"
#include "renderer_tables.h"
#include <algorithm>
#include <cstring>

using namespace RendererTables;

static constexpr int DIR_FWD_X[4]   = { 0,  1,  0, -1};
static constexpr int DIR_FWD_Y[4]   = {-1,  0,  1,  0};
static constexpr int DIR_RIGHT_X[4] = { 1,  0, -1,  0};
static constexpr int DIR_RIGHT_Y[4] = { 0,  1,  0, -1};

void DungeonRenderer::init(ResourceManager* res, Video* video) {
    res_ = res;
    video_ = video;
    d3grCache_.clear();
}

const D3GR* DungeonRenderer::getD3GR(uint32_t resId) {
    if (!res_ || resId == 0) return nullptr;
    auto it = d3grCache_.find(resId);
    if (it != d3grCache_.end()) return &it->second;

    const auto* raw = res_->get(resId);
    if (!raw || raw->empty()) return nullptr;

    D3GR gr;
    if (!gr.parse(*raw)) return nullptr;
    auto [ins, _] = d3grCache_.emplace(resId, std::move(gr));
    return &ins->second;
}

void DungeonRenderer::onLevelLoaded(const DungeonLevel& level) {
    // Apply shared HUD/UI palette first (RES.001 entry 25 = 0x80010019), then tileset wall palette
    if (const D3GR* uiPal = getD3GR(makeResId(1, 0x0019))) {
        video_->setPaletteFromD3GR(*uiPal);
    }
    uint32_t base = level.tilesetBaseRes();
    for (uint32_t off : {0u, 2u, 3u, 1u}) {
        if (const D3GR* ts = getD3GR(base + off)) {
            if (ts->palette().present) {
                video_->setPaletteFromD3GR(*ts);
                break;
            }
        }
    }
}

int DungeonRenderer::getWallFrameWidth(uint32_t wallResId, int frameIdx) {
    if (frameIdx >= 15 && frameIdx <= 46) {
        return WALL_FRAME_WIDTH_15_46[frameIdx - 15];
    }
    const D3GR* gr = getD3GR(wallResId);
    if (!gr) return 0;
    D3GRFrame f;
    if (gr->decodeFrame(static_cast<uint16_t>(frameIdx), f)) {
        return f.width;
    }
    return 0;
}

void DungeonRenderer::renderView(DungeonLevel& level, int px, int py, int dir, int stepPhase) {
    if (!res_ || !video_) return;
    dir &= 3;
    stepPhase = std::clamp(stepPhase, 0, 3);

    uint32_t baseRes = level.tilesetBaseRes();

    // 1. Sample 21 frustum cells
    for (int i = 0; i < 21; ++i) {
        int fx = FRUSTUM_CELLS[i].fwd;
        int lx = FRUSTUM_CELLS[i].lat;
        cellX_[i] = (px + fx * DIR_FWD_X[dir] + lx * DIR_RIGHT_X[dir]) & 63;
        cellY_[i] = (py + fx * DIR_FWD_Y[dir] + lx * DIR_RIGHT_Y[dir]) & 63;
        cellVisible_[i] = true;
    }

    // Mark player cell explored
    level.flagsAt(px, py) |= 0x01;

    // Map 21 cells to 29 wall slots (default 0xFF = open)
    std::memset(slotWall_, 0xFF, sizeof(slotWall_));
    for (int s = 0; s < 29; ++s) slotCellIdx_[s] = -1;

    for (int c = 0; c < 21; ++c) {
        uint8_t w = level.cell(cellX_[c], cellY_[c]);
        if (cellVisible_[c]) {
            level.flagsAt(cellX_[c], cellY_[c]) |= 0x01;
        }
        uint8_t s0 = CELL_TO_SLOTS[c][0];
        uint8_t s1 = CELL_TO_SLOTS[c][1];
        if (s0 < 28) { slotWall_[s0] = w; slotCellIdx_[s0] = c; }
        if (s1 < 28) { slotWall_[s1] = w; slotCellIdx_[s1] = c; }

        // If solid wall (0 or 1), occlude cells behind it
        if (w == 0 || w == 1) {
            for (int k = 0; k < 4; ++k) {
                uint8_t occ = CELL_OCCLUDE[c][k];
                if (occ > 0 && occ < 21) {
                    cellVisible_[occ] = false;
                }
            }
        }
    }

    // 2. Draw floor & ceiling backdrops (opaque, 0x13da0)
    video_->clear(0);
    D3GRFrame frame;
    if (const D3GR* floorGr = getD3GR(baseRes + 3)) {
        uint16_t fi = static_cast<uint16_t>(stepPhase < floorGr->numFrames() ? stepPhase : 0);
        if (floorGr->decodeFrame(fi, frame)) {
            video_->blitFrame(frame, 0, 0, Video::BLIT_OPAQUE, 7);
        }
    }
    if (const D3GR* ceilGr = getD3GR(baseRes + 2)) {
        uint16_t fi = static_cast<uint16_t>(stepPhase < ceilGr->numFrames() ? stepPhase : 0);
        if (ceilGr->decodeFrame(fi, frame)) {
            video_->blitFrame(frame, 0, 0, Video::BLIT_OPAQUE, 7);
        }
    }

    // 3. Painter's algorithm back-to-front: slots 27 -> 0 (0x14a13)
    // Interleave floor things at depth boundaries (slots 23..27 = depth 4, 14..22 = depth 3, 7..13 = depth 2, 2..6 = depth 1, 0..1 = depth 0)
    for (int slot = 27; slot >= 0; --slot) {
        int cIdx = slotCellIdx_[slot];
        int cx = (cIdx >= 0) ? cellX_[cIdx] : px;
        int cy = (cIdx >= 0) ? cellY_[cIdx] : py;

        uint8_t wallType = slotWall_[slot];
        int frameIdx = SLOT_BASE_FRAME[slot] + stepPhase + SLOT_FRAME_ADD[slot];
        uint32_t wallRes = baseRes + (wallType == 1 ? 1u : 0u);
        int w = getWallFrameWidth(wallRes, frameIdx);
        int xOff = static_cast<int>(SLOT_X_MULT[slot]) * w;
        uint32_t blitFlags = (SLOT_HFLIP[slot] == 2) ? Video::BLIT_FLIP_H : 0;

        if (wallType != 0xFF && wallType != 2) {
            if (const D3GR* wallGr = getD3GR(wallRes)) {
                if (frameIdx >= 0 && frameIdx < wallGr->numFrames()) {
                    if (wallGr->decodeFrame(static_cast<uint16_t>(frameIdx), frame)) {
                        video_->blitFrame(frame, xOff, 0, blitFlags, 7);
                    }
                }
            }
            // Wall-mounted decals / switches / keyholes on this wall face
            if (cIdx >= 0) {
                drawWallDecals(level, cx, cy, slot, dir, stepPhase, xOff, frameIdx);
            }
        } else if (cIdx >= 0 && cellVisible_[cIdx]) {
            // Open cell: draw doors, arches, pits, stairs, monsters, NPCs, items, props!
            // Avoid drawing floor things twice for cells that map to 2 wall slots: draw on the primary (lower) slot
            if (CELL_TO_SLOTS[cIdx][0] == slot) {
                drawFloorThings(level, cx, cy, slot, dir);
            }
        }
    }
}

void DungeonRenderer::drawWallDecals(const DungeonLevel& level, int cellX, int cellY, int slot,
                                     int dir, int stepPhase, int xOff, int frameIdx) {
    uint16_t cur = level.headAt(cellX, cellY);
    uint8_t wantFace = static_cast<uint8_t>((SLOT_FACE_DIR[slot] + dir) & 3);
    uint32_t blitFlags = (SLOT_HFLIP[slot] == 2) ? Video::BLIT_FLIP_H : 0;
    D3GRFrame frame;

    while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
        const auto& t = level.things[cur];
        if (t.type == Thing::TYPE_SWITCH || t.type == Thing::TYPE_WALL_DECAL ||
            t.type == Thing::TYPE_KEYHOLE || t.type == Thing::TYPE_DECAL5 ||
            t.type == Thing::TYPE_DECAL6 || t.type == Thing::TYPE_STAIRS) {
            uint8_t tFace = (t.flags >> 4) & 0x0F;
            if (tFace == 0x0F || (tFace & 3) == wantFace) {
                if (const D3GR* gr = getD3GR(t.resId)) {
                    int fi = std::min<int>(frameIdx, static_cast<int>(gr->numFrames()) - 1);
                    if (fi >= 0 && gr->decodeFrame(static_cast<uint16_t>(fi), frame)) {
                        video_->blitFrame(frame, xOff, 0, blitFlags, 7);
                    }
                }
            }
        }
        cur = t.next;
    }
}

void DungeonRenderer::drawFloorThings(const DungeonLevel& level, int cellX, int cellY, int slot, int dir) {
    // Compute depth & lateral offset relative to player for scaling and screen placement
    int cIdx = slotCellIdx_[slot];
    if (cIdx < 0) return;
    int fwd = FRUSTUM_CELLS[cIdx].fwd;
    int lat = FRUSTUM_CELLS[cIdx].lat;
    if (fwd <= 0) return; // Don't draw things on player's own feet blocking camera

    // Distance-based scale, floor Y, lateral X spacing, and shade level (calibrated for 320x200 viewport, center x=160, horizon y=80)
    static constexpr int32_t DEPTH_SCALE[5] = { 0x10000, 0x0F000, 0x09800, 0x06400, 0x04400 };
    static constexpr int     DEPTH_BASEY[5] = { 175,     148,     122,     106,     96 };
    static constexpr int     DEPTH_LATX[5]  = { 160,     140,     86,      56,      38 };
    static constexpr int     DEPTH_SHADE[5] = { 7,       7,       5,       3,       2 };

    int d = std::clamp(fwd, 1, 4);
    int32_t scale = DEPTH_SCALE[d];
    int centerX = 160 + lat * DEPTH_LATX[d];
    int baseY = DEPTH_BASEY[d];
    int shade = DEPTH_SHADE[d];

    uint16_t cur = level.headAt(cellX, cellY);
    D3GRFrame frame;

    while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
        const auto& t = level.things[cur];
        cur = t.next;

        if (t.type == Thing::TYPE_DOOR) {
            // Draw door (closed or open frame)
            if (const D3GR* gr = getD3GR(t.resId)) {
                int fi = 0;
                if (t.state == 0) {
                    // Closed door: use wall-slot frame if available, else scaled frame 0
                    int wf = SLOT_BASE_FRAME[slot] + SLOT_FRAME_ADD[slot];
                    if (wf < gr->numFrames() && gr->decodeFrame(static_cast<uint16_t>(wf), frame)) {
                        int xOff = static_cast<int>(SLOT_X_MULT[slot]) * getWallFrameWidth(t.resId, wf);
                        video_->blitFrame(frame, xOff, 0, (SLOT_HFLIP[slot] == 2) ? Video::BLIT_FLIP_H : 0, 7);
                        continue;
                    }
                    fi = 0;
                } else {
                    continue; // Open door is passable/invisible
                }
                if (gr->decodeFrame(static_cast<uint16_t>(fi), frame)) {
                    int sw = static_cast<int>((static_cast<int64_t>(frame.width) * scale) >> 16);
                    int sh = static_cast<int>((static_cast<int64_t>(frame.height) * scale) >> 16);
                    video_->blitFrameScaled(frame, centerX - sw / 2, baseY - sh, scale, scale, 0, shade);
                }
            }
            continue;
        }

        if (t.type == Thing::TYPE_MONSTER || t.type == Thing::TYPE_NPC) {
            if (t.type == Thing::TYPE_MONSTER && t.state != 0) continue; // dead monster
            if (const D3GR* gr = getD3GR(t.resId)) {
                uint16_t fi = static_cast<uint16_t>(t.frame % std::max<uint16_t>(1, gr->numFrames()));
                if (gr->decodeFrame(fi, frame)) {
                    int sw = static_cast<int>((static_cast<int64_t>(frame.width) * scale) >> 16);
                    int sh = static_cast<int>((static_cast<int64_t>(frame.height) * scale) >> 16);
                    video_->blitFrameScaled(frame, centerX - sw / 2, baseY - sh, scale, scale, 0, shade);
                }
            }
            continue;
        }

        if (t.type == Thing::TYPE_ITEM || t.type == Thing::TYPE_PROP || t.type == Thing::TYPE_CONTAINER) {
            if (const D3GR* gr = getD3GR(t.resId)) {
                uint16_t fi = static_cast<uint16_t>(t.frame % std::max<uint16_t>(1, gr->numFrames()));
                if (gr->decodeFrame(fi, frame)) {
                    int32_t itemScale = (t.type == Thing::TYPE_ITEM) ? (scale * 2 / 3) : scale;
                    int sw = static_cast<int>((static_cast<int64_t>(frame.width) * itemScale) >> 16);
                    int sh = static_cast<int>((static_cast<int64_t>(frame.height) * itemScale) >> 16);
                    video_->blitFrameScaled(frame, centerX - sw / 2, baseY - sh, itemScale, itemScale, 0, shade);
                }
            }
            continue;
        }
    }
}

void DungeonRenderer::renderAutomap(const DungeonLevel& level, int px, int py, int dir) {
    if (!video_) return;
    // Semi-opaque dark parchment background centered on screen
    const int mapX = 40, mapY = 12, mapW = 240, mapH = 148;
    const int tileSz = 4;
    video_->fillRect(mapX - 2, mapY - 2, mapW + 4, mapH + 4, 15);
    video_->fillRect(mapX, mapY, mapW, mapH, 1);

    int cols = mapW / tileSz;
    int rows = mapH / tileSz;
    int startX = px - cols / 2;
    int startY = py - rows / 2;

    for (int ry = 0; ry < rows; ++ry) {
        for (int rx = 0; rx < cols; ++rx) {
            int mx = (startX + rx) & 63;
            int my = (startY + ry) & 63;
            if ((level.flagsAt(mx, my) & 0x01) == 0) continue; // unexplored

            uint8_t c = level.cell(mx, my);
            int sx = mapX + rx * tileSz;
            int sy = mapY + ry * tileSz;
            if (c == 0xFF || c == 0x02) {
                video_->fillRect(sx, sy, tileSz, tileSz, 7); // floor
            } else {
                video_->fillRect(sx, sy, tileSz, tileSz, 8); // wall
            }

            // Highlight doors / monsters / items / stairs
            uint16_t cur = level.headAt(mx, my);
            while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
                const auto& t = level.things[cur];
                if (t.type == Thing::TYPE_DOOR) video_->fillRect(sx + 1, sy + 1, 2, 2, 14);
                else if (t.type == Thing::TYPE_MONSTER && t.state == 0) video_->fillRect(sx + 1, sy + 1, 2, 2, 12);
                else if (t.type == Thing::TYPE_ITEM) video_->fillRect(sx + 1, sy + 1, 2, 2, 11);
                else if (t.type == Thing::TYPE_STAIRS || t.type == Thing::TYPE_TELEPORTER) video_->fillRect(sx + 1, sy + 1, 2, 2, 13);
                cur = t.next;
            }
        }
    }

    // Draw player arrow at center
    int pcx = mapX + (cols / 2) * tileSz + 1;
    int pcy = mapY + (rows / 2) * tileSz + 1;
    video_->fillRect(pcx, pcy, 2, 2, 15);
    video_->putPixel(pcx + DIR_FWD_X[dir & 3] * 2, pcy + DIR_FWD_Y[dir & 3] * 2, 14);
}
