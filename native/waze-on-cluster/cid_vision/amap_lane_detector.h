// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 BMW G38 ID7 HUD Mod Contributors
//
// Clean-room Amap / CarPlay center-display (CID) lane-guidance detector for BMW iDrive 7.
// Supports both CarPlay Split-Screen Dashboard (top-right frosted card) and Full-Screen
// Navigation (top-left turn card), including dim non-recommended gray arrows, compound
// arrows (straight+right, left+U-turn), and special variable-lane (可变车道) raw cutouts.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace g38_vision {

enum class PixelFormat {
    BGRA32 = 0,
    RGB24 = 1,
};

struct LaneGlyph {
    std::string dirs;    // Compact direction tokens: S, L, R, U (e.g. "S", "LU", "SR")
    bool recommended = false;
    bool unclassified = false; // e.g. variable lane (可变车道) or non-arrow icon
    uint32_t x0 = 0, x1 = 0;
};

struct LaneCutout {
    uint32_t w = 0;
    uint32_t h = 0;
    uint64_t hash = 0;
    std::vector<uint8_t> rgba; // Straight-alpha RGBA (w * h * 4)
};

struct DetectionResult {
    bool active = false;
    bool hasUnclassified = false;
    std::string appName;      // "amap" | "carplay"
    std::string zoneName;     // "split_right" | "full_left" | "none"
    std::string spec;         // e.g. "S|S*|SR*"
    std::vector<LaneGlyph> lanes;
    LaneCutout cutout;
    std::string diag;
};

class AmapLaneDetector {
public:
    AmapLaneDetector() = default;
    void reset();
    DetectionResult detect(const uint8_t *frame, uint32_t fw, uint32_t fh, PixelFormat fmt);

private:
    int missStreak_ = 0;
    int confirmStreak_ = 0;
    DetectionResult lastGood_;
};

}  // namespace g38_vision
