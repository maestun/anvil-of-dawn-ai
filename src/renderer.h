#pragma once
#include "d3gr.h"
#include "level.h"
#include "res.h"
#include "video.h"
#include <cstdint>
#include <unordered_map>

class DungeonRenderer {
public:
    void init(ResourceManager* res, Video* video);

    // Load level palette from tileset & clear sprite cache when changing levels
    void onLevelLoaded(const DungeonLevel& level);

    // Render 3D first-person dungeon view into Video framebuffer (viewport 0,0..320,200)
    void renderView(DungeonLevel& level, int px, int py, int dir, int stepPhase = 0);

    // Render smooth 90-degree turn intermediate frame (ANVIL.EXE 0x144a4 + 0x14614, turnPhase 0..2)
    void renderTurnView(DungeonLevel& level, int px, int py, int primaryDir, int altDir, int turnPhase);

    // Render automap overlay (centered on player)
    void renderAutomap(const DungeonLevel& level, int px, int py, int dir, int panX = 0, int panY = 0);

    // Helper: get parsed D3GR from ResourceManager (cached)
    const D3GR* getD3GR(uint32_t resId);

private:
    void drawWallDecals(const DungeonLevel& level, int cellX, int cellY, int slot, int dir, int stepPhase, int xOff, int frameIdx);
    void drawFloorThings(const DungeonLevel& level, int cellX, int cellY, int cIdx, int dir, int stepPhase,
                         int turnPhaseShift = 0);
    int getWallFrameWidth(uint32_t wallResId, int frameIdx);

    ResourceManager* res_ = nullptr;
    Video* video_ = nullptr;
    std::unordered_map<uint32_t, D3GR> d3grCache_;

    // Frustum working buffers
    int cellX_[21] = {};
    int cellY_[21] = {};
    bool cellVisible_[21] = {};
    uint8_t slotWall_[29] = {};
    int slotCellIdx_[29] = {};
};
