#include "renderer.h"
#include "renderer_tables.h"
#include "turn_tables.h"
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
    // 1. Load shared UI/item palette (0..143) from RES.001[25]
    if (const D3GR* uiPal = getD3GR(makeResId(1, 0x0019))) {
        video_->setPaletteFromD3GR(*uiPal);
    }
    // 2. Load dungeon tileset palette (208..255) from RES.004[tilesetId * 27]
    uint32_t base = level.tilesetBaseRes();
    for (uint32_t off : {0u, 2u, 3u, 1u}) {
        if (const D3GR* ts = getD3GR(base + off)) {
            if (ts->palette().present) {
                video_->setPaletteFromD3GR(*ts);
                break;
            }
        }
    }
    // 3. Load monster/NPC/prop palettes (144..207) from RES.003 for entities present on this level
    for (int i = 0; i < DungeonLevel::MAX_THINGS; ++i) {
        const auto& t = level.things[i];
        if (t.type == Thing::TYPE_MONSTER || t.type == Thing::TYPE_NPC || t.type == Thing::TYPE_PROP) {
            if (const D3GR* gr = getD3GR(t.resId)) {
                if (gr->palette().present) {
                    video_->setPaletteFromD3GR(*gr);
                }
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

        // If solid wall (0 or 1) OR closed double door (TYPE_ARCH), occlude cells behind it (matching DOSBox 08_check.png!)
        bool blocksVision = (w == 0 || w == 1);
        if (!blocksVision && cellVisible_[c]) {
            uint16_t cur = level.headAt(cellX_[c], cellY_[c]);
            while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
                const auto& t = level.things[cur];
                if (t.type == Thing::TYPE_ARCH && t.frame < 3) { blocksVision = true; break; }
                cur = t.next;
            }
        }
        if (blocksVision) {
            for (int k = 0; k < 4; ++k) {
                uint8_t occ = CELL_OCCLUDE[c][k];
                if (occ > 0 && occ < 21) {
                    cellVisible_[occ] = false;
                }
            }
        }
    }

    // Apply exact ANVIL.EXE (0x1442c) SLOT_OCCLUDE wall-face occlusion pass
    for (int i = 0; i < 29; ++i) {
        if (slotWall_[i] != 0xFF) {
            for (int j = i + 1; j < 29; ++j) {
                if (SLOT_OCCLUDE[i][j] != 0) {
                    slotWall_[j] = 0xFF;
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

    // 3. Exact ANVIL.EXE 0x14a13..0x14cf4 painter's algorithm back-to-front: slots 27 -> 0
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
        }
        // Exact ANVIL.EXE 0x14bb1..0x14be7: wall decals / doors / stairs are drawn for EVERY slot (even when wallType == 0xFF!)
        if (cIdx >= 0) {
            drawWallDecals(level, cx, cy, slot, dir, stepPhase, xOff, frameIdx);
        }

        // Exact ANVIL.EXE 0x14bec..0x14cf4 floor-thing interleaving at the 4 depth boundaries:
        auto drawCellThingsIfOpen = [&](int ci) {
            if (ci < 0 || ci >= 21 || !cellVisible_[ci]) return;
            uint8_t rawCell = level.cell(cellX_[ci], cellY_[ci]);
            if (rawCell == 0xFF || rawCell == 0x02) {
                drawFloorThings(level, cellX_[ci], cellY_[ci], ci, dir, stepPhase, 0);
            }
        };
        if (slot == 19) {
            drawCellThingsIfOpen(12);
            drawCellThingsIfOpen(13);
            drawCellThingsIfOpen(15);
        } else if (slot == 10) {
            drawCellThingsIfOpen(7);
            drawCellThingsIfOpen(8);
            drawCellThingsIfOpen(10);
        } else if (slot == 5) {
            drawCellThingsIfOpen(5);
            if (stepPhase <= 1) {
                drawCellThingsIfOpen(3);
                drawCellThingsIfOpen(4);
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
        cur = t.next;
        if (!(t.flags & 0x02)) continue; // 0x1ecd8: visibility flag bit 1

        if (t.type == Thing::TYPE_DOOR) {
            // Exact ANVIL.EXE 0x1ece6..0x1ed18: doors (RES.004[base+7/8]) have 8 frames for wall frameIdx 0x24..0x2B (36..43)
            if (t.state == 0 && frameIdx >= 36 && frameIdx <= 43) {
                if (const D3GR* gr = getD3GR(t.resId)) {
                    uint16_t df = static_cast<uint16_t>(frameIdx - 36);
                    if (df < gr->numFrames() && gr->decodeFrame(df, frame) && !frame.pixels.empty()) {
                        video_->blitFrame(frame, xOff, 0, blitFlags, 7);
                    }
                }
            }
            continue;
        }

        if (t.type == Thing::TYPE_SWITCH || t.type == Thing::TYPE_WALL_DECAL ||
            t.type == Thing::TYPE_KEYHOLE || t.type == Thing::TYPE_DECAL5 ||
            t.type == Thing::TYPE_DECAL6 || t.type == Thing::TYPE_STAIRS) {
            uint8_t tFace = (t.flags >> 4) & 0x0F;
            if (tFace == 0x0F || (tFace & 3) == wantFace) {
                if (const D3GR* gr = getD3GR(t.resId)) {
                    // Never clamp frameIdx to numFrames-1 (prevents drawing wrong-depth frames!)
                    if (frameIdx >= 0 && frameIdx < gr->numFrames() &&
                        gr->decodeFrame(static_cast<uint16_t>(frameIdx), frame) && !frame.pixels.empty()) {
                        video_->blitFrame(frame, xOff, 0, blitFlags, 7);
                    }
                }
            }
        }
    }
}

void DungeonRenderer::drawFloorThings(const DungeonLevel& level, int cellX, int cellY, int cIdx, int dir, int stepPhase,
                                      int turnPhaseShift) {
    if (cIdx < 0 || cIdx >= 21) return;
    int fwd = FRUSTUM_CELLS[cIdx].fwd;
    int lat = FRUSTUM_CELLS[cIdx].lat;
    if (fwd <= 0 || fwd > 3) return;

    // Exact ANVIL.EXE 0x65ed4 depth-step table (entries 0..14):
    // depthIdx = (4 - fwd) * 4 + stepPhase  (fwd=1,p=0 -> 12; fwd=2,p=0 -> 8; fwd=3,p=0 -> 4/5)
    struct DepthProj { int32_t scaleDiv; int16_t xOff; int16_t yOff; uint8_t shade; };
    static constexpr DepthProj PROJ[15] = {
        {0,       0,   0, 0}, // 0
        {0,       0,   0, 0}, // 1
        {0,       0,   0, 0}, // 2
        {0,       0,   0, 0}, // 3
        {0x24000, 91, 61, 0}, // 4 (fwd=3, p=0)
        {0x228bb, 86, 58, 0}, // 5 (fwd=3, p=1)
        {0x20253, 80, 54, 1}, // 6 (fwd=3, p=2)
        {0x1d777, 73, 49, 2}, // 7 (fwd=3, p=3)
        {0x1ac9b, 64, 44, 3}, // 8 (fwd=2, p=0)
        {0x18381, 54, 37, 4}, // 9 (fwd=2, p=1)
        {0x158f9, 41, 29, 5}, // 10 (fwd=2, p=2)
        {0x12cef, 24, 16, 6}, // 11 (fwd=2, p=3)
        {0x10000,  0,  0, 7}, // 12 (fwd=1, p=0)
        {0x0d71e,-32,-16, 7}, // 13 (fwd=1, p=1)
        {0x0adf8,-77,-43, 7}, // 14 (fwd=1, p=2)
    };

    // Exact ANVIL.EXE 0x652bc smooth-turn lateral shift & vertical adjustment table (33 entries: 3*cIdx + phase)
    struct TurnProj { int16_t xStep; int16_t yAdj; };
    static constexpr TurnProj TURN_PROJ[33] = {
        {  0,  0}, {  0,  0}, {  0,  0}, // cIdx=0
        {  0,  0}, {  0,  0}, {  0,  0}, // cIdx=1
        {  0,  0}, {  0,  0}, {  0,  0}, // cIdx=2
        { 74, -5}, {160,-10}, {218, -7}, // cIdx=3 (fwd=1, lat=-1)
        { 57, 12}, {107, 22}, {176, 67}, // cIdx=4 (fwd=1, lat=+1)
        { 76,  7}, {126, 12}, {160, 23}, // cIdx=5 (fwd=1, lat= 0)
        {  0,  0}, {  0,  0}, {  0,  0}, // cIdx=6
        {100, -2}, {184,  0}, {265,  6}, // cIdx=7 (fwd=2, lat=-1)
        { 76, -2}, {186,  6}, {270, 16}, // cIdx=8 (fwd=2, lat=+1)
        {  0,  0}, {  0,  0}, {  0,  0}, // cIdx=9
        { 98,  5}, {163,  9}, {272, 21}, // cIdx=10 (fwd=2, lat= 0)
    };

    int depthIdx = (4 - fwd) * 4 + stepPhase;
    // Exact ANVIL.EXE 0x2016a: depthIdx < 4 or >= 15 has scaleDiv == 0 (past camera / culled)
    if (depthIdx < 4 || depthIdx >= 15) return;
    const auto& dp = PROJ[depthIdx];
    if (dp.scaleDiv <= 0) return;

    // Exact ANVIL.EXE 0x1fbe7..0x1fc07 & 0x20167..0x2023f lateral projection:
    // Stationary (turnPhaseShift == 0): xOff += (4 * getWallFrameWidth(baseRes, depthIdx + 31) * lat) / 5
    // (scales smoothly lockstep with the walls across stepPhase 0..3!).
    // Turning (turnPhaseShift in -3..-1 or +1..+3): adds exact 0x652bc TURN_PROJ[tIdx].{xStep, yAdj}!
    int wallW = getWallFrameWidth(level.tilesetBaseRes(), depthIdx + 31);
    int latOff = (4 * wallW * lat) / 5;
    int turnAddX = 0, turnAddY = 0;
    if (turnPhaseShift != 0) {
        int tIdx = (turnPhaseShift < 0) ? (3 * cIdx + turnPhaseShift + 3) : (3 * cIdx + turnPhaseShift - 1);
        int sign = (turnPhaseShift < 0) ? -1 : 1;
        if (tIdx >= 0 && tIdx < 33) {
            turnAddX = sign * TURN_PROJ[tIdx].xStep;
            turnAddY = TURN_PROJ[tIdx].yAdj;
        }
    }
    int projX = dp.xOff + latOff + turnAddX;
    int projY = dp.yOff + turnAddY;

    uint16_t cur = level.headAt(cellX, cellY);
    D3GRFrame frame;

    while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
        const auto& t = level.things[cur];
        cur = t.next;

        if (t.type == Thing::TYPE_ARCH) {
            // Animate sliding double doors (RES.004[4]: frames 0..4 front, 5..9 side per ANVIL.EXE 0x200be..0x20108)
            if (t.frame >= 5) continue;
            if (const D3GR* gr = getD3GR(t.resId)) {
                int archFrame = t.frame;
                if (((dir & 1) != (t.aux & 1)) && archFrame + 5 < gr->numFrames()) {
                    archFrame += 5; // Side view of double doors!
                }
                uint16_t df = static_cast<uint16_t>(std::min<int>(archFrame, std::max(0, static_cast<int>(gr->numFrames()) - 1)));
                if (gr->decodeFrame(df, frame) && !frame.pixels.empty()) {
                    video_->blitFrameScaled(frame, projX, projY, dp.scaleDiv, dp.scaleDiv, 0, dp.shade);
                }
            }
            continue;
        }

        if (t.type == Thing::TYPE_PIT && (t.flags & 0x02)) {
            if (const D3GR* gr = getD3GR(t.resId)) {
                if (gr->decodeFrame(0, frame) && !frame.pixels.empty()) {
                    video_->blitFrameScaled(frame, projX, projY, dp.scaleDiv, dp.scaleDiv, 0, dp.shade);
                }
            }
            continue;
        }

        if ((t.type == Thing::TYPE_SECRET_W1 && !(t.flags & 0x01)) ||
            (t.type == Thing::TYPE_SECRET_W2 && !(t.flags & 0x01))) {
            if (const D3GR* gr = getD3GR(t.resId)) {
                if (gr->decodeFrame(0, frame) && !frame.pixels.empty()) {
                    video_->blitFrameScaled(frame, projX, projY, dp.scaleDiv, dp.scaleDiv, 0, dp.shade);
                }
            }
            continue;
        }

        if (t.type == Thing::TYPE_SPECIAL && (t.flags & 0x01)) {
            if (const D3GR* gr = getD3GR(t.resId)) {
                uint16_t fi = static_cast<uint16_t>((t.frame) % std::max<uint16_t>(1, gr->numFrames()));
                if (gr->decodeFrame(fi, frame) && !frame.pixels.empty()) {
                    const D3GRPalette* palOv = gr->palette().present ? &gr->palette() : nullptr;
                    video_->blitFrameScaled(frame, projX, projY, dp.scaleDiv, dp.scaleDiv, 0, dp.shade, palOv);
                }
            }
            continue;
        }

        if (t.type == Thing::TYPE_MONSTER || t.type == Thing::TYPE_CORPSE || t.type == Thing::TYPE_NPC ||
            t.type == Thing::TYPE_ITEM || t.type == Thing::TYPE_PROP) {
            // Dead monsters (state == 1) remain visible on their final corpse frame (non-blocking)
            // Never blit RES.001 UI/editor placeholders onto the 3D dungeon floor
            if (resFileNum(t.resId) == 1) continue;
            if (const D3GR* gr = getD3GR(t.resId)) {
                uint16_t fi = static_cast<uint16_t>(t.frame % std::max<uint16_t>(1, gr->numFrames()));
                if (gr->decodeFrame(fi, frame) && !frame.pixels.empty()) {
                    const D3GRPalette* palOv = (resFileNum(t.resId) == 3 && gr->palette().present) ? &gr->palette() : nullptr;
                    uint32_t fl = (t.flags & 0x04) ? Video::BLIT_FLIP_H : 0;
                    int drawX = projX;
                    if (fl & Video::BLIT_FLIP_H) {
                        // Exact ANVIL.EXE 0x201b4..0x201ee: horizontal-flip compensation for scaled sprites
                        drawX += static_cast<int>((0x1400000LL / dp.scaleDiv) - 320);
                    }
                    video_->blitFrameScaled(frame, drawX, projY, dp.scaleDiv, dp.scaleDiv, fl, dp.shade, palOv);
                }
                // Exact ANVIL.EXE 0x1ffe0..0x20021 & 0x20249..0x202a4: secondary overlay blit (NPC talking mouth / cloak)
                if ((t.type == Thing::TYPE_NPC || t.type == Thing::TYPE_MONSTER) && t.param < level.monsters.size()) {
                    const auto& m = level.monsters[t.param];
                    if (m.overlayFrame != 0 && m.overlayResId != 0) {
                        if (const D3GR* ovGr = getD3GR(m.overlayResId)) {
                            if (m.overlayFrame < ovGr->numFrames() && ovGr->decodeFrame(m.overlayFrame, frame) && !frame.pixels.empty()) {
                                const D3GRPalette* ovPal = (resFileNum(m.overlayResId) == 3 && ovGr->palette().present) ? &ovGr->palette() : nullptr;
                                video_->blitFrameScaled(frame, projX, projY, dp.scaleDiv, dp.scaleDiv, 0, dp.shade, ovPal);
                            }
                        }
                    }
                }
            }
            continue;
        }
    }
}

void DungeonRenderer::renderTurnView(DungeonLevel& level, int px, int py, int primaryDir, int altDir, int turnPhase) {
    if (!res_ || !video_) return;
    primaryDir &= 3;
    altDir &= 3;
    turnPhase = std::clamp(turnPhase, 0, 2);

    uint32_t baseRes = level.tilesetBaseRes();

    // Helper: sample 29-slot wall + 21-cell coord/visibility arrays for a given direction with occlusion
    auto sampleDir = [&](int d, uint8_t outWalls[29], int outCX[29], int outCY[29],
                         int outCellX[21], int outCellY[21], bool outCellVis[21]) {
        std::memset(outWalls, 0xFF, 29);
        for (int s = 0; s < 29; ++s) { outCX[s] = -1; outCY[s] = -1; }
        std::memset(outCellVis, 1, 21);
        for (int c = 0; c < 21; ++c) {
            int cx = (px + FRUSTUM_CELLS[c].fwd * DIR_FWD_X[d] + FRUSTUM_CELLS[c].lat * DIR_RIGHT_X[d]) & 63;
            int cy = (py + FRUSTUM_CELLS[c].fwd * DIR_FWD_Y[d] + FRUSTUM_CELLS[c].lat * DIR_RIGHT_Y[d]) & 63;
            outCellX[c] = cx; outCellY[c] = cy;
            uint8_t w = level.cell(cx, cy);
            uint8_t s0 = CELL_TO_SLOTS[c][0];
            uint8_t s1 = CELL_TO_SLOTS[c][1];
            if (s0 < 28) { outWalls[s0] = w; outCX[s0] = cx; outCY[s0] = cy; }
            if (s1 < 28) { outWalls[s1] = w; outCX[s1] = cx; outCY[s1] = cy; }
            if (w == 0 || w == 1) {
                for (int k = 0; k < 4; ++k) {
                    uint8_t occ = CELL_OCCLUDE[c][k];
                    if (occ > 0 && occ < 21) outCellVis[occ] = false;
                }
            }
        }
        for (int i = 0; i < 29; ++i) {
            if (outWalls[i] != 0xFF) {
                for (int j = i + 1; j < 29; ++j) {
                    if (SLOT_OCCLUDE[i][j] != 0) outWalls[j] = 0xFF;
                }
            }
        }
    };

    uint8_t priWalls[29], secWalls[29];
    int priCX[29], priCY[29], secCX[29], secCY[29];
    int priCellX[21], priCellY[21], secCellX[21], secCellY[21];
    bool priCellVis[21], secCellVis[21];
    sampleDir(primaryDir, priWalls, priCX, priCY, priCellX, priCellY, priCellVis);
    sampleDir(altDir, secWalls, secCX, secCY, secCellX, secCellY, secCellVis);

    // Helper: draw scaled wall decals on a wall slice during turn (0x1ecac)
    auto drawTurnDecals = [&](int cx, int cy, int slot, int dirForFace, uint8_t pf, int x, int32_t sx, uint32_t fl) {
        if (cx < 0 || cy < 0 || sx <= 0) return;
        uint8_t wantFace = static_cast<uint8_t>((SLOT_FACE_DIR[slot] + dirForFace) & 3);
        uint16_t cur = level.headAt(cx, cy);
        D3GRFrame df;
        while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
            const auto& t = level.things[cur];
            cur = t.next;
            if (!(t.flags & 0x02)) continue;
            if (t.type == Thing::TYPE_DOOR) {
                if (t.state == 0 && pf >= 36 && pf <= 43) {
                    if (const D3GR* gr = getD3GR(t.resId)) {
                        uint16_t dfi = static_cast<uint16_t>(pf - 36);
                        if (dfi < gr->numFrames() && gr->decodeFrame(dfi, df) && !df.pixels.empty()) {
                            if (sx == 0x10000) video_->blitFrame(df, x, 0, fl, 7);
                            else video_->blitFrameScaled(df, x, 0, sx, 0x10000, fl, 7);
                        }
                    }
                }
                continue;
            }
            if (t.type == Thing::TYPE_SWITCH || t.type == Thing::TYPE_WALL_DECAL ||
                t.type == Thing::TYPE_KEYHOLE || t.type == Thing::TYPE_DECAL5 ||
                t.type == Thing::TYPE_DECAL6 || t.type == Thing::TYPE_STAIRS) {
                uint8_t tFace = (t.flags >> 4) & 0x0F;
                if (tFace == 0x0F || (tFace & 3) == wantFace) {
                    if (const D3GR* gr = getD3GR(t.resId)) {
                        if (pf < gr->numFrames() && gr->decodeFrame(pf, df) && !df.pixels.empty()) {
                            if (sx == 0x10000) video_->blitFrame(df, x, 0, fl, 7);
                            else video_->blitFrameScaled(df, x, 0, sx, 0x10000, fl, 7);
                        }
                    }
                }
            }
        }
    };

    // 1. Draw turn floor & ceiling (frame turnPhase + 4, 0x13da0)
    video_->clear(0);
    D3GRFrame frame;
    if (const D3GR* floorGr = getD3GR(baseRes + 3)) {
        uint16_t fi = static_cast<uint16_t>((turnPhase + 4 < floorGr->numFrames()) ? (turnPhase + 4) : 0);
        if (floorGr->decodeFrame(fi, frame)) video_->blitFrame(frame, 0, 0, Video::BLIT_OPAQUE, 7);
    }
    if (const D3GR* ceilGr = getD3GR(baseRes + 2)) {
        uint16_t fi = static_cast<uint16_t>((turnPhase + 4 < ceilGr->numFrames()) ? (turnPhase + 4) : 0);
        if (ceilGr->decodeFrame(fi, frame)) video_->blitFrame(frame, 0, 0, Video::BLIT_OPAQUE, 7);
    }

    int ebp = turnPhase + 1; // Exact ANVIL.EXE 0x1461d: 1, 2, 3
    auto drawTurnThings = [&](int ci, bool isPrimary) {
        const bool* vis = isPrimary ? priCellVis : secCellVis;
        const int* cxArr = isPrimary ? priCellX : secCellX;
        const int* cyArr = isPrimary ? priCellY : secCellY;
        if (ci < 0 || ci >= 21 || !vis[ci]) return;
        uint8_t rawCell = level.cell(cxArr[ci], cyArr[ci]);
        if (rawCell == 0xFF || rawCell == 0x02) {
            drawFloorThings(level, cxArr[ci], cyArr[ci], ci, isPrimary ? primaryDir : altDir, 0, isPrimary ? ebp : -ebp);
        }
    };

    // 2. Exact ANVIL.EXE 0x14668..0x14919 painter's algorithm back-to-front (slots 27 -> 0)
    for (int c = 27; c >= 0; --c) {
        // Primary view
        uint8_t pw = priWalls[c];
        uint8_t pf = TurnTables::TURN_FRAME[turnPhase][c];
        if (pf != 0xFF && pw != 2) {
            int x = TurnTables::TURN_XOFF[turnPhase][c];
            int32_t sx = TurnTables::TURN_SCALEX[turnPhase][c];
            uint32_t fl = (TurnTables::TURN_FLAGS_PRI[c] == 2) ? Video::BLIT_FLIP_H : 0;
            if (pw != 0xFF) {
                uint32_t wallRes = baseRes + (pw == 1 ? 1u : 0u);
                if (const D3GR* wallGr = getD3GR(wallRes)) {
                    if (pf < wallGr->numFrames() && wallGr->decodeFrame(pf, frame)) {
                        if (sx == 0x10000) video_->blitFrame(frame, x, 0, fl, 7);
                        else if (sx > 0) video_->blitFrameScaled(frame, x, 0, sx, 0x10000, fl, 7);
                    }
                }
            }
            if (priCX[c] >= 0 && priCY[c] >= 0) {
                drawTurnDecals(priCX[c], priCY[c], c, primaryDir, pf, x, sx, fl);
            }
        }
        // Secondary view (turnPhase + 3)
        uint8_t sw = secWalls[c];
        uint8_t sf = TurnTables::TURN_FRAME[turnPhase + 3][c];
        if (sf != 0xFF && sw != 2) {
            int x = TurnTables::TURN_XOFF[turnPhase + 3][c];
            int32_t sx = TurnTables::TURN_SCALEX[turnPhase + 3][c];
            uint32_t fl = (TurnTables::TURN_FLAGS_SEC[c] == 2) ? Video::BLIT_FLIP_H : 0;
            if (sw != 0xFF) {
                uint32_t wallRes = baseRes + (sw == 1 ? 1u : 0u);
                if (const D3GR* wallGr = getD3GR(wallRes)) {
                    if (sf < wallGr->numFrames() && wallGr->decodeFrame(sf, frame)) {
                        if (sx == 0x10000) video_->blitFrame(frame, x, 0, fl, 7);
                        else if (sx > 0) video_->blitFrameScaled(frame, x, 0, sx, 0x10000, fl, 7);
                    }
                }
            }
            if (secCX[c] >= 0 && secCY[c] >= 0) {
                drawTurnDecals(secCX[c], secCY[c], c, altDir, sf, x, sx, fl);
            }
        }
        // Exact ANVIL.EXE 0x1483c..0x148f8 floor-thing interleaving during smooth 90-degree turns:
        if (c == 10) {
            drawTurnThings(10, true);
            drawTurnThings(7, true);
            drawTurnThings(8, true);
            drawTurnThings(10, false);
            drawTurnThings(8, false);
        } else if (c == 5) {
            drawTurnThings(5, true);
            drawTurnThings(4, true);
            drawTurnThings(3, true);
        } else if (c == 2) {
            drawTurnThings(5, false);
        }
    }
}

void DungeonRenderer::renderAutomap(const DungeonLevel& level, int px, int py, int dir, int panX, int panY) {
    if (!video_) return;
    // Authentic DOSBox Automap (ANVIL.EXE 0x2ba0d..0x2c750, matching 11_automap.png!):
    // Left area (0..247) = 8x8 tiled RES.001[60] map sprites on RES.001[83] parchment.
    const D3GR* tiles = getD3GR(makeResId(1, 60));
    const D3GR* side  = getD3GR(makeResId(1, 59));
    const D3GR* fSmall  = getD3GR(makeResId(1, 2));
    const D3GR* fOrange = getD3GR(makeResId(1, 6));
    D3GRFrame fr;

    const int tileSz = 8;
    const int cols = 248 / tileSz; // 31 columns
    const int rows = 200 / tileSz; // 25 rows
    int startX = px - cols / 2 + panX;
    int startY = py - rows / 2 + panY;

    video_->setClip(0, 0, 248, 200);
    for (int ry = 0; ry < rows; ++ry) {
        for (int rx = 0; rx < cols; ++rx) {
            int mx = (startX + rx) & 63;
            int my = (startY + ry) & 63;
            if ((level.flagsAt(mx, my) & 0x01) == 0) continue; // unexplored

            uint8_t c = level.cell(mx, my);
            int sx = rx * tileSz;
            int sy = ry * tileSz;
            uint16_t baseTile = (c == 0xFF || c == 0x02) ? 19 : 14; // 19=tan floor, 14=beveled brown wall
            if (tiles && tiles->decodeFrame(baseTile, fr)) {
                video_->blitFrame(fr, sx - fr.xOffset, sy - fr.yOffset, 0, 7);
            } else {
                video_->fillRect(sx, sy, tileSz, tileSz, (c == 0xFF || c == 0x02) ? 10 : 1);
            }

            // Overlay doors, stairs, monsters, NPCs, chests/items using exact RES.001[60] icons
            uint16_t cur = level.headAt(mx, my);
            while (cur != 0xFFFF && cur < DungeonLevel::MAX_THINGS) {
                const auto& t = level.things[cur];
                int iconFrame = -1;
                if (t.type == Thing::TYPE_ARCH) iconFrame = 10;                             // door
                else if (t.type == Thing::TYPE_DOOR && (t.w1 != 0 || t.w2 != 0)) iconFrame = ((t.flags >> 4) & 1) ? 8 : 7; // stairs down/up
                else if (t.type == Thing::TYPE_STAIRS) iconFrame = 8;
                else if (t.type == Thing::TYPE_MONSTER && t.state == 0) iconFrame = 39;     // live monster
                else if (t.type == Thing::TYPE_CORPSE || (t.type == Thing::TYPE_MONSTER && t.state != 0)) iconFrame = 40; // dead monster
                else if (t.type == Thing::TYPE_NPC) iconFrame = 41;                         // NPC
                else if (t.type == Thing::TYPE_PLATE) iconFrame = 24;                       // pressure plate
                else if (t.type == Thing::TYPE_ITEM || t.type == Thing::TYPE_PROP || t.type == Thing::TYPE_CONTAINER) {
                    video_->fillRect(sx + 2, sy + 2, 4, 4, 192); // bright magenta object dot (RES.001[25] idx 192, matching DOSBox 11_automap.png)
                }
                if (iconFrame >= 0 && tiles && tiles->decodeFrame(static_cast<uint16_t>(iconFrame), fr)) {
                    video_->blitFrame(fr, sx - fr.xOffset, sy - fr.yOffset, 0, 7);
                }
                cur = t.next;
            }
        }
    }

    // Player directional gold arrow relative to panned viewport (RES.001[59] frames 12..15)
    int psx = (cols / 2 - panX) * tileSz;
    int psy = (rows / 2 - panY) * tileSz;
    if (psx >= 0 && psx < 248 && psy >= 0 && psy < 200) {
        static constexpr uint16_t DIR_ARROW[4] = {12, 13, 14, 15};
        if (side && side->decodeFrame(DIR_ARROW[dir & 3], fr)) {
            video_->blitFrame(fr, psx + 1, psy + 1, 0, 7);
        } else {
            video_->fillRect(psx + 2, psy + 2, 4, 4, 60);
        }
    }
    video_->resetClip();

    // Right-hand Automap Sidebar: exact ANVIL.EXE 0x2bf6e..0x2bf81 blits RES.001[61] frame 25 at (248, 0)
    // (speckled crimson marble legend panel, gold frame, parchment title plaque, stone bevels, bottom toolbar).
    const D3GR* sideBg = getD3GR(makeResId(1, 61));
    if (sideBg && sideBg->numFrames() > 25 && sideBg->decodeFrame(25, fr)) {
        video_->blitFrame(fr, 248, 0, 0, 7);
    } else {
        video_->fillRect(248, 0, 72, 200, 1);
    }
    // Top-right return/character button + bottom toolbar icons from RES.001[59] (0x2bf9b)
    if (side) {
        if (side->numFrames() > 10 && side->decodeFrame(10, fr)) {
            video_->blitFrame(fr, 0, 0, 0, 7);
        }
    }

    // Level title banner from exact RES.000[508 + levelId * 2] at (x=256..312, y=33 & y=39, ANVIL.EXE 0x2c050..0x2c091)
    if (res_) {
        std::string l1 = res_->getString(static_cast<uint16_t>(508 + (level.levelId % 32) * 2));
        std::string l2 = res_->getString(static_cast<uint16_t>(509 + (level.levelId % 32) * 2));
        if (l1.empty()) l1 = "LEVEL " + std::to_string(level.levelId + 1);
        const D3GR* fTitle = fSmall ? fSmall : fOrange;
        if (fTitle) {
            if (l2.empty() || l2 == " ") {
                video_->drawText(*fTitle, 284 - video_->measureText(*fTitle, l1) / 2, 36, l1, 7);
            } else {
                video_->drawText(*fTitle, 284 - video_->measureText(*fTitle, l1) / 2, 33, l1, 7);
                video_->drawText(*fTitle, 284 - video_->measureText(*fTitle, l2) / 2, 39, l2, 7);
            }
        }
    }

    // Exact ANVIL.EXE 0x2c218 legend rows (icons at x=255, y=50 + i*10; labels at x=265)
    struct LegendRow { int icon; const char* label; };
    static constexpr LegendRow LEGEND[9] = {
        {39, "live monster"},
        {40, "dead monster"},
        {41, "npc"},
        {-1, "object"},
        {10, "door"},
        { 8, "stairs(down)"},
        { 7, "stairs(up)"},
        { 4, "ill'ry wall"},
        {24, "pressure plate"},
    };
    for (int i = 0; i < 9; ++i) {
        int ry = 50 + i * 10;
        if (LEGEND[i].icon >= 0 && tiles && tiles->decodeFrame(static_cast<uint16_t>(LEGEND[i].icon), fr)) {
            video_->blitFrame(fr, 255 - fr.xOffset, ry - fr.yOffset, 0, 7);
        } else {
            video_->fillRect(257, ry + 2, 4, 4, 192); // bright magenta (RES.001[25] idx 192)
        }
        if (fSmall) {
            video_->drawText(*fSmall, 265, ry, LEGEND[i].label, 7);
        }
    }
}
