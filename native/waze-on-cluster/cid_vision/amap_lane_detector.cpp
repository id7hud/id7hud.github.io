// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 BMW G38 ID7 HUD Mod Contributors
//
// Clean-room Amap / CarPlay CID lane-guidance detector & cutout extractor.
// Supports ALL 3 CarPlay Amap themes on BMW G38 iDrive 7 1920x720 CID captures:
//   1. Full-Screen Night / Dark Card (bright arrows on dark bg 0..145)
//   2. Split-Screen Frosted Glass Card (day & night, translucent bg 55..225)
//   3. Full-Screen Daytime Light / White Card (dark arrows on light bg 165..255,
//      automatically inverted to crisp bright white/silver for additive HUD glass!)

#include "amap_lane_detector.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace g38_vision {
namespace {

struct Rgb {
    uint8_t r, g, b;
};

inline Rgb readPx(const uint8_t *frame, uint32_t fw, uint32_t x, uint32_t y, PixelFormat fmt) {
    if (fmt == PixelFormat::RGB24) {
        const size_t o = ((size_t)y * fw + x) * 3;
        return {frame[o], frame[o + 1], frame[o + 2]};
    }
    const size_t o = ((size_t)y * fw + x) * 4;
    return {frame[o + 2], frame[o + 1], frame[o]};
}

inline int lumaOf(const Rgb &p) {
    return (77 * (int)p.r + 150 * (int)p.g + 29 * (int)p.b) >> 8;
}

inline int colorDist(const Rgb &a, const Rgb &b) {
    const int dr = (int)a.r - (int)b.r;
    const int dg = (int)a.g - (int)b.g;
    const int db = (int)a.b - (int)b.b;
    return (int)std::sqrt((double)(dr * dr + dg * dg + db * db));
}

inline uint8_t clampU8(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

uint64_t fnv1a(const uint8_t *data, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

struct Roi {
    const char *name;
    float x0, y0, x1, y1;
    bool allowFrosted;
};

struct BgStats {
    Rgb mean;
    int luma;
    float spread;
    bool darkOnLight; /* true for Daytime Light / Bright Frosted cards with dark arrows */
    bool valid;
};

/* Estimate card background color from horizontal sample rows inside [rx0..rx1]. */
BgStats sampleStripBg(const uint8_t *frame, uint32_t fw, uint32_t fh, PixelFormat fmt,
                      uint32_t rx0, uint32_t rx1, uint32_t yTop, uint32_t yBot, bool allowFrosted) {
    BgStats out{{0, 0, 0}, 0, 999.0f, false, false};
    if (rx1 <= rx0 + 32 || yBot >= fh) return out;
    std::vector<int> rs, gs, bs;
    rs.reserve(128);
    gs.reserve(128);
    bs.reserve(128);
    const uint32_t step = std::max<uint32_t>(2, (rx1 - rx0) / 48);
    const uint32_t ys[2] = {yTop, yBot};
    for (int yi = 0; yi < 2; yi++) {
        const uint32_t y = ys[yi];
        for (uint32_t x = rx0; x < rx1; x += step) {
            const Rgb p = readPx(frame, fw, x, y, fmt);
            rs.push_back(p.r);
            gs.push_back(p.g);
            bs.push_back(p.b);
        }
    }
    if (rs.size() < 16) return out;
    std::sort(rs.begin(), rs.end());
    std::sort(gs.begin(), gs.end());
    std::sort(bs.begin(), bs.end());
    const size_t n = rs.size();
    const size_t q25 = n / 4, q50 = n / 2, q75 = (n * 3) / 4;
    out.mean = {(uint8_t)rs[q50], (uint8_t)gs[q50], (uint8_t)bs[q50]};
    out.luma = lumaOf(out.mean);
    const int iqr = (rs[q75] - rs[q25]) + (gs[q75] - gs[q25]) + (bs[q75] - bs[q25]);
    out.spread = (float)iqr / 3.0f;
    const float maxSpread = allowFrosted ? 36.0f : 24.0f;
    out.darkOnLight = (out.luma >= 165);
    out.valid = (out.spread <= maxSpread);
    return out;
}

struct CardSpan {
    uint32_t x0, x1;
    BgStats bg;
};

/* Find all horizontally uniform turn-card strips (>= 320px on 1920px wide CID) inside [rx0..rx1],
 * checking BOTH yTop AND yBot rows simultaneously so small map pills (e.g. 130px "减速" badge)
 * cannot merge with dark map tiles into a fake turn card. */
std::vector<CardSpan> findCardSpans(const uint8_t *frame, uint32_t fw, uint32_t fh, PixelFormat fmt,
                                    uint32_t rx0, uint32_t rx1, uint32_t yTop, uint32_t yBot,
                                    bool allowFrosted) {
    std::vector<CardSpan> spans;
    const uint32_t minSpanW = std::max<uint32_t>(260, fw / 7); /* ~274 px on 1920px CID; real turn cards are 480..740 px, '减速' pill is ~140 px */
    if (rx1 <= rx0 + minSpanW || yBot >= fh) return spans;
    const int maxStepDist = allowFrosted ? 28 : 18;
    const int maxTopBotDist = allowFrosted ? 36 : 22;

    uint32_t x = rx0;
    while (x + minSpanW <= rx1) {
        const Rgb seedT = readPx(frame, fw, x, yTop, fmt);
        const Rgb seedB = readPx(frame, fw, x, yBot, fmt);
        if (colorDist(seedT, seedB) > maxTopBotDist) {
            x += 8;
            continue;
        }
        Rgb refT = seedT, refB = seedB;
        uint32_t ex = x + 4;
        int bad = 0;
        while (ex < rx1) {
            const Rgb pt = readPx(frame, fw, ex, yTop, fmt);
            const Rgb pb = readPx(frame, fw, ex, yBot, fmt);
            /* Require BOTH top and bottom borders to stay uniform and match each other */
            const bool okT = colorDist(pt, refT) <= maxStepDist && colorDist(pt, seedT) <= maxStepDist + 22;
            const bool okB = colorDist(pb, refB) <= maxStepDist && colorDist(pb, seedB) <= maxStepDist + 22;
            const bool okTB = colorDist(pt, pb) <= maxTopBotDist;
            if (okT && okB && okTB) {
                bad = 0;
                if (allowFrosted) {
                    refT.r = (uint8_t)(((int)refT.r * 3 + (int)pt.r) >> 2);
                    refT.g = (uint8_t)(((int)refT.g * 3 + (int)pt.g) >> 2);
                    refT.b = (uint8_t)(((int)refT.b * 3 + (int)pt.b) >> 2);
                    refB.r = (uint8_t)(((int)refB.r * 3 + (int)pb.r) >> 2);
                    refB.g = (uint8_t)(((int)refB.g * 3 + (int)pb.g) >> 2);
                    refB.b = (uint8_t)(((int)refB.b * 3 + (int)pb.b) >> 2);
                }
            } else {
                if (++bad >= 3) break;
            }
            ex += 4;
        }
        const uint32_t runEnd = (ex > (uint32_t)(bad * 4)) ? (ex - bad * 4) : x;
        if (runEnd >= x + minSpanW) {
            const BgStats bg = sampleStripBg(frame, fw, fh, fmt, x + 10, runEnd - 10, yTop, yBot, allowFrosted);
            if (bg.valid) {
                spans.push_back({x, runEnd, bg});
            }
            /* Advance by half the span so a map-blended prefix never skips the true card span! */
            x = std::max(x + 64, (x + runEnd) / 2);
        } else {
            x = std::max(x + 8, ex);
        }
    }
    return spans;
}

struct ColumnRun {
    uint32_t x0, x1;
    uint32_t y0, y1;
    uint32_t ink;
    int p85Contrast; /* signed foreground contrast strength (always >= 0) */
    bool isDivider;
};

struct GlyphShape {
    bool isArrowLike = false;   /* clean directional arrow geometry (not dense Chinese text) */
    bool isDenseText = false;   /* multi-stroke Chinese character (e.g. 公/里/晨/晖/可变) */
    LaneGlyph glyph;
};

/* Analyze a single candidate lane glyph inside [x0..x1, y0..y1] of the binary foreground mask. */
GlyphShape analyzeGlyph(const std::vector<uint8_t> &fgMask, uint32_t mw, uint32_t mh,
                        const ColumnRun &run, int maxContrast) {
    GlyphShape res;
    LaneGlyph &g = res.glyph;
    g.x0 = run.x0;
    g.x1 = run.x1;
    g.recommended = (run.p85Contrast >= (int)(maxContrast * 0.72f));

    const uint32_t gw = run.x1 > run.x0 ? (run.x1 - run.x0) : 1;
    const uint32_t gh = run.y1 > run.y0 ? (run.y1 - run.y0) : 1;
    if (gw < 5 || gh < 14) {
        g.unclassified = true;
        return res;
    }

    auto pxAt = [&](uint32_t lx, uint32_t ly) -> bool {
        const uint32_t gx = run.x0 + lx;
        const uint32_t gy = run.y0 + ly;
        if (gx >= mw || gy >= mh) return false;
        return fgMask[(size_t)gy * mw + gx] != 0;
    };

    float zInk[3][3] = {};
    float zArea[3][3] = {};
    uint32_t totalInk = 0;
    int multiRunRows = 0;
    int midTwoStemRows = 0;
    int upperTwoStemRows = 0;
    int botLeftInk = 0, botCenterInk = 0, botRightInk = 0;
    int leftHalfInk = 0, rightHalfInk = 0;
    int topMaxRowW = 0, botMaxRowW = 0, topTipW = 0;
    int midLeftWingInk = 0, midRightWingInk = 0;

    for (uint32_t ly = 0; ly < gh; ly++) {
        const int zy = std::min(2, (int)((ly * 3) / gh));
        int runsOnRow = 0;
        bool inRun = false;
        uint32_t firstX = gw, lastX = 0;
        int rowCnt = 0;
        for (uint32_t lx = 0; lx < gw; lx++) {
            const int zx = std::min(2, (int)((lx * 3) / gw));
            zArea[zy][zx] += 1.0f;
            if (pxAt(lx, ly)) {
                zInk[zy][zx] += 1.0f;
                totalInk++;
                rowCnt++;
                if (lx < gw / 2) leftHalfInk++; else rightHalfInk++;
                if (firstX == gw) firstX = lx;
                lastX = lx;
                if (!inRun) { runsOnRow++; inRun = true; }
                if (ly >= (gh * 2) / 3) {
                    if (lx < gw / 3) botLeftInk++;
                    else if (lx >= (gw * 2) / 3) botRightInk++;
                    else botCenterInk++;
                }
                if (ly >= (gh * 32) / 100 && ly <= (gh * 68) / 100) {
                    if (lx < (gw * 28) / 100) midLeftWingInk++;
                    if (lx >= (gw * 72) / 100) midRightWingInk++;
                }
            } else {
                inRun = false;
            }
        }
        if (ly < (gh * 12) / 100 && rowCnt > topTipW) topTipW = rowCnt;
        if (ly < (gh * 42) / 100 && rowCnt > topMaxRowW) topMaxRowW = rowCnt;
        if (ly >= (gh * 55) / 100 && rowCnt > botMaxRowW) botMaxRowW = rowCnt;
        if (runsOnRow >= 3) multiRunRows++;
        if (runsOnRow == 2 && firstX < gw / 3 && lastX >= (gw * 2) / 3) {
            if (ly >= gh / 3 && ly <= (gh * 2) / 3) midTwoStemRows++;
            if (ly >= gh / 6 && ly < gh / 2) upperTwoStemRows++;
        }
    }

    float d[3][3] = {};
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            d[r][c] = zArea[r][c] > 0.0f ? (zInk[r][c] / zArea[r][c]) : 0.0f;
        }
    }
    const float fillRatio = (float)totalInk / (float)(gw * gh);
    const float aspect = (float)gw / (float)gh;

    /* Dense multi-stroke Chinese characters (公/里/进/入/晨/晖/可变) */
    if (multiRunRows >= (int)(gh * 0.22f) || (fillRatio > 0.44f && multiRunRows >= 3)) {
        res.isDenseText = true;
        g.unclassified = true;
        return res;
    }

    /* Clean arrow-like glyph check: has a vertical stem + directional head/arm, low stroke complexity!
     * Rejects plain thin digits like '1' unless there is a true wide head or lateral turn arm. */
    const float lrSym = totalInk > 0 ? (float)std::abs(leftHalfInk - rightHalfInk) / (float)totalInk : 1.0f;
    const float midBandArea = (float)std::max<uint32_t>(1, ((gh * 36) / 100) * ((gw * 28) / 100));
    const float midLeftDen = (float)midLeftWingInk / midBandArea;
    const float midRightDen = (float)midRightWingInk / midBandArea;
    const bool hasPointedHead = (topMaxRowW >= (int)(botMaxRowW * 1.40f) && topTipW < topMaxRowW);
    const bool hasLowerStem = (d[2][0] > 0.16f || d[2][1] > 0.18f || d[2][2] > 0.16f);
    const bool hasTurnArm = (midLeftDen >= 0.16f || midRightDen >= 0.16f ||
                             (d[0][0] > 0.18f && d[0][1] > 0.18f) ||
                             (d[0][2] > 0.18f && d[0][1] > 0.18f));
    if (hasLowerStem && fillRatio >= 0.09f && fillRatio <= 0.46f &&
        (hasPointedHead || (hasTurnArm && aspect >= 0.36f))) {
        res.isArrowLike = true;
    }

    /* Also populate best-effort vector spec (for diagnostics / optional vector mode) */
    if (hasPointedHead && aspect < 0.72f && lrSym < 0.22f && botMaxRowW <= (int)(gw * 0.48f) &&
        d[0][1] > 0.22f && d[1][1] > 0.22f && d[2][1] > 0.20f &&
        midLeftDen < 0.16f && midRightDen < 0.16f) {
        g.dirs = "S";
        return res;
    }

    bool hasU = false, hasL = false, hasR = false, hasS = false;
    const bool rightTrunk = (d[2][2] > 0.18f || (d[2][1] > 0.20f && botRightInk > botLeftInk * 2));
    const bool leftTrunk  = (d[2][0] > 0.18f || (d[2][1] > 0.20f && botLeftInk > botRightInk * 2));
    const bool topArch    = (d[0][1] > 0.22f && (d[0][0] > 0.12f || d[0][2] > 0.12f));

    int lowLeftWidthMax = 0;
    for (uint32_t ly = (gh * 45) / 100; ly < (gh * 88) / 100; ly++) {
        int cnt = 0;
        for (uint32_t lx = 0; lx < (gw * 55) / 100; lx++) {
            if (pxAt(lx, ly)) cnt++;
        }
        if (cnt > lowLeftWidthMax) lowLeftWidthMax = cnt;
    }
    const bool leftDownHead = (d[1][0] > 0.18f && d[2][0] > 0.08f && lowLeftWidthMax >= (int)(gw * 0.20f));

    if (rightTrunk && topArch && (midTwoStemRows >= (int)(gh * 0.12f) || upperTwoStemRows >= (int)(gh * 0.12f)) && leftDownHead) {
        hasU = true;
        int topLeftArmRows = 0;
        for (uint32_t ly = 0; ly < (gh * 40) / 100; ly++) {
            int leftPx = 0;
            for (uint32_t lx = 0; lx < (gw * 26) / 100; lx++) {
                if (pxAt(lx, ly)) leftPx++;
            }
            if (leftPx >= (int)(gw * 0.12f)) topLeftArmRows++;
        }
        if (topLeftArmRows >= (int)(gh * 0.10f) && d[0][0] > 0.18f) hasL = true;
    }

    if (!hasU) {
        int topEdgeCenter = 0;
        for (uint32_t ly = 0; ly < (gh * 15) / 100; ly++) {
            for (uint32_t lx = (gw * 30) / 100; lx < (gw * 70) / 100; lx++) {
                if (pxAt(lx, ly)) topEdgeCenter++;
            }
        }
        const float topTipDen = (float)topEdgeCenter / (float)std::max<uint32_t>(1, ((gh * 15) / 100) * ((gw * 40) / 100));
        const bool strongLeftArm  = !leftTrunk  && (midLeftDen >= 0.18f || (d[0][0] > 0.22f && d[1][0] > 0.18f));
        const bool strongRightArm = !rightTrunk && (midRightDen >= 0.18f || (d[0][2] > 0.22f && d[1][2] > 0.18f));

        if (strongLeftArm && !strongRightArm && rightTrunk && topTipDen < 0.24f) hasL = true;
        else if (strongRightArm && !strongLeftArm && leftTrunk && topTipDen < 0.24f) hasR = true;
        else {
            if (hasPointedHead && topTipDen >= 0.14f && d[1][1] >= 0.18f) hasS = true;
            if (strongLeftArm) hasL = true;
            if (strongRightArm) hasR = true;
            if (hasS && hasL && !hasR && rightTrunk && d[2][1] < 0.16f) hasS = false;
            if (hasS && hasR && !hasL && leftTrunk && d[2][1] < 0.16f) hasS = false;
        }
    }

    if (hasL) g.dirs.push_back('L');
    if (hasS) g.dirs.push_back('S');
    if (hasR) g.dirs.push_back('R');
    if (hasU) g.dirs.push_back('U');
    if (g.dirs.empty()) g.unclassified = true;
    return res;
}

struct StripCandidate {
    bool ok = false;
    float score = 0.0f;
    uint32_t bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
    int dividerCnt = 0;
    BgStats bg{};
    std::vector<ColumnRun> runs;
    std::vector<uint8_t> fgMask;
    uint32_t mw = 0, mh = 0;
};

/* Search one candidate ROI for a horizontal lane-guidance strip (both dark & light cards!). */
StripCandidate findLaneStripInRoi(const uint8_t *frame, uint32_t fw, uint32_t fh,
                                  PixelFormat fmt, const Roi &roi) {
    StripCandidate best;
    const uint32_t rx0 = (uint32_t)(fw * roi.x0);
    const uint32_t ry0 = (uint32_t)(fh * roi.y0);
    const uint32_t rx1 = std::min(fw, (uint32_t)(fw * roi.x1));
    const uint32_t ry1 = std::min(fh, (uint32_t)(fh * roi.y1));
    if (rx1 <= rx0 + 120 || ry1 <= ry0 + 48) return best;

    const uint32_t stripHeights[2] = {44, 58};
    for (int hi = 0; hi < 2; hi++) {
        const uint32_t sh = stripHeights[hi];
        if (ry0 + sh + 6 >= ry1) continue;
        for (uint32_t y0 = ry0; y0 + sh + 6 < ry1; y0 += 8) {
            const uint32_t y1 = y0 + sh;
            const auto spans = findCardSpans(frame, fw, fh, fmt, rx0, rx1, y0, y1, roi.allowFrosted);
            for (const auto &span : spans) {
                const BgStats &bg = span.bg;
                const uint32_t sxLeft = span.x0 + 6;
                const uint32_t sxRight = span.x1 - 6;
                if (sxRight <= sxLeft + 140) continue;

                const uint32_t iy0 = y0 + 4;
                const uint32_t iy1 = y1 - 4;
                const uint32_t ih = iy1 - iy0;
                const uint32_t iw = sxRight - sxLeft;
                std::vector<uint8_t> mask((size_t)iw * ih, 0);
                std::vector<uint16_t> colCnt(iw, 0);

                /* Support BOTH bright-on-dark (Night / Dark Frosted) AND dark-on-light (Daytime White / Bright Frosted)!
                 * For mid-tone frosted cards (luma 135..175), test the dominant polarity automatically. */
                const int polCount = (bg.luma >= 135 && bg.luma <= 175) ? 2 : 1;
                for (int pi = 0; pi < polCount; pi++) {
                    const bool darkOnLight = (polCount == 1) ? bg.darkOnLight : (pi == 1);
                    std::fill(mask.begin(), mask.end(), 0);
                    std::fill(colCnt.begin(), colCnt.end(), 0);

                    /* Local per-column background from top & bottom border rows (handles frosted glass gradients!) */
                    std::vector<int> colBgLuma(iw, bg.luma);
                    std::vector<Rgb> colBgRgb(iw, bg.mean);
                    for (uint32_t lx = 0; lx < iw; lx++) {
                        const Rgb pt = readPx(frame, fw, sxLeft + lx, y0, fmt);
                        const Rgb pb = readPx(frame, fw, sxLeft + lx, y1, fmt);
                        colBgRgb[lx] = {
                            (uint8_t)(((int)pt.r + (int)pb.r) >> 1),
                            (uint8_t)(((int)pt.g + (int)pb.g) >> 1),
                            (uint8_t)(((int)pt.b + (int)pb.b) >> 1)
                        };
                        colBgLuma[lx] = lumaOf(colBgRgb[lx]);
                    }

                    const int minDl = darkOnLight ? 20 : 18;
                    for (uint32_t ly = 0; ly < ih; ly++) {
                        const uint32_t y = iy0 + ly;
                        for (uint32_t lx = 0; lx < iw; lx++) {
                            const Rgb p = readPx(frame, fw, sxLeft + lx, y, fmt);
                            const int lum = lumaOf(p);
                            const int localBg = colBgLuma[lx];
                            const int dl = darkOnLight ? (localBg - lum) : (lum - localBg);
                            const int cd = colorDist(p, colBgRgb[lx]);
                            if (dl >= minDl || (dl >= 10 && cd >= 24)) {
                                mask[(size_t)ly * iw + lx] = 1;
                                colCnt[lx]++;
                            }
                        }
                    }

                    /* Segment contiguous X runs */
                    std::vector<ColumnRun> rawRuns;
                    uint32_t lx = 0;
                    while (lx < iw) {
                        while (lx < iw && colCnt[lx] < 2) lx++;
                        if (lx >= iw) break;
                        const uint32_t sx0 = lx;
                        uint32_t inkSum = 0;
                        while (lx < iw && colCnt[lx] >= 2) {
                            inkSum += colCnt[lx];
                            lx++;
                        }
                        const uint32_t sx1 = lx;
                        const uint32_t rw = sx1 - sx0;
                        if (rw > (uint32_t)(ih * 1.45f) || inkSum < 14) continue;

                        uint32_t gy0 = ih, gy1 = 0;
                        std::vector<int> contrasts;
                        contrasts.reserve(inkSum);
                        for (uint32_t y = 0; y < ih; y++) {
                            for (uint32_t x = sx0; x < sx1; x++) {
                                if (!mask[(size_t)y * iw + x]) continue;
                                if (y < gy0) gy0 = y;
                                if (y + 1 > gy1) gy1 = y + 1;
                                const int lum = lumaOf(readPx(frame, fw, sxLeft + x, iy0 + y, fmt));
                                const int dl = darkOnLight ? (colBgLuma[x] - lum) : (lum - colBgLuma[x]);
                                contrasts.push_back(std::max(0, dl));
                            }
                        }
                        if (gy1 <= gy0 + 12) continue;
                        std::sort(contrasts.begin(), contrasts.end());
                        const int p85 = contrasts[(contrasts.size() * 85) / 100];
                        const bool isDiv = (rw <= 5 && (gy1 - gy0) >= (ih * 45) / 100);
                        rawRuns.push_back({sx0, sx1, gy0, gy1, inkSum, p85, isDiv});
                    }

                    std::vector<ColumnRun> glyphs;
                    for (const auto &r : rawRuns) {
                        if (r.isDivider) continue;
                        const uint32_t rw = r.x1 - r.x0;
                        const uint32_t rh = r.y1 - r.y0;
                        if (rw >= 6 && rw <= 54 && rh >= 16 && rh <= 44 && rh <= ih - 2) {
                            glyphs.push_back(r);
                        }
                    }
                    if (glyphs.size() < 2 || glyphs.size() > 8) continue;

                    /* Tightest contiguous horizontal cluster of 2..8 lane icons */
                    std::vector<ColumnRun> cluster;
                    for (size_t i = 0; i < glyphs.size(); ) {
                        std::vector<ColumnRun> cur;
                        cur.push_back(glyphs[i]);
                        size_t j = i + 1;
                        while (j < glyphs.size()) {
                            const uint32_t gap = glyphs[j].x0 > cur.back().x1 ? (glyphs[j].x0 - cur.back().x1) : 0;
                            const uint32_t refH = cur[0].y1 - cur[0].y0;
                            const uint32_t jH = glyphs[j].y1 - glyphs[j].y0;
                            const int dyTop = std::abs((int)glyphs[j].y0 - (int)cur[0].y0);
                            const int dyBot = std::abs((int)glyphs[j].y1 - (int)cur[0].y1);
                            if (gap <= (uint32_t)(refH * 2.25f) && dyTop <= 9 && dyBot <= 9 &&
                                jH >= (refH * 65) / 100 && jH <= (refH * 145) / 100) {
                                cur.push_back(glyphs[j]);
                                j++;
                            } else {
                                break;
                            }
                        }
                        if (cur.size() > cluster.size()) cluster = cur;
                        i = j;
                    }
                    if (cluster.size() < 2 || cluster.size() > 8) continue;

                    /* Verify clean background flanks AND horizontal centering inside the turn card! */
                    const uint32_t cx0 = cluster.front().x0;
                    const uint32_t cx1 = cluster.back().x1;
                    const uint32_t cw = cx1 - cx0;
                    if (cw < 40 || cw > (uint32_t)(iw * 0.88f)) continue;
                    if (cx0 < 12 || cx1 + 12 > iw) continue;
                    const float clusterMid = 0.5f * (float)(cx0 + cx1);
                    const float cardMid = 0.5f * (float)iw;
                    if (std::fabs(clusterMid - cardMid) > (float)iw * 0.18f) continue;

                    int clusterDivs = 0;
                    for (const auto &r : rawRuns) {
                        if (r.isDivider && r.x1 + 14 >= cx0 && r.x0 <= cx1 + 14) clusterDivs++;
                    }

                    int bestContrast = 0;
                    for (const auto &g : cluster) {
                        if (g.p85Contrast > bestContrast) bestContrast = g.p85Contrast;
                    }
                    if (bestContrast < 38) continue;

                    const uint32_t shift = (cx0 > 10 ? cx0 - 10 : 0);
                    const uint32_t candMw = std::min(iw, cx1 + 10) - shift;
                    std::vector<uint8_t> candMask((size_t)candMw * ih, 0);
                    for (uint32_t y = 0; y < ih; y++) {
                        std::memcpy(&candMask[(size_t)y * candMw], &mask[(size_t)y * iw + shift], candMw);
                    }

                    /* Validate lane-bar structure WITHOUT fragile exact-direction guessing:
                     *  - Reject 2-character Chinese labels (e.g. "减速", "限速", "禁行") when no lane divider exists:
                     *    a genuine 2-lane arrow bar has BOTH glyphs arrow-like, zero dense Chinese chars, and >=1 classified arrow.
                     *  - For 3..8 lanes without dividers, require >=2 arrow-like icons and <=30% dense chars (allows 1 "可变" among 4+ lanes).
                     *  - For divided variable lanes (e.g. "↑|可变" or 6x "|可变|"), allow >=1 divider with arrow OR >=2 dividers. */
                    int arrowLikeCnt = 0, denseTextCnt = 0, clsCnt = 0;
                    for (const auto &r : cluster) {
                        ColumnRun rr = r;
                        rr.x0 -= shift;
                        rr.x1 -= shift;
                        const GlyphShape gs = analyzeGlyph(candMask, candMw, ih, rr, bestContrast);
                        if (gs.isArrowLike) arrowLikeCnt++;
                        if (gs.isDenseText) denseTextCnt++;
                        if (!gs.glyph.unclassified) clsCnt++;
                    }
                    const int nGlyphs = (int)cluster.size();
                    const bool validTwoArrows = (nGlyphs == 2 && denseTextCnt == 0 && arrowLikeCnt == 2 && clsCnt >= 1);
                    const bool validMultiArrows = (nGlyphs >= 3 && arrowLikeCnt >= 2 && denseTextCnt * 10 <= nGlyphs * 3);
                    const bool validDividedArrow = (clusterDivs >= 1 && arrowLikeCnt >= 1 && nGlyphs >= 2);
                    const bool validDividedVars = (clusterDivs >= 2 && nGlyphs >= 2 && denseTextCnt >= 1);
                    if (!validTwoArrows && !validMultiArrows && !validDividedArrow && !validDividedVars) continue;
                    /* Reject high-spread border/road-text straddle strips (spr > 16) that have
                     * zero classified directional arrows and fewer than 2 vertical lane dividers. */
                    if (bg.spread > 16.0f && clsCnt == 0 && clusterDivs < 2) continue;

                    BgStats candBg = bg;
                    candBg.darkOnLight = darkOnLight;
                    float score = (float)arrowLikeCnt * 16.0f
                                + (float)clsCnt * 8.0f
                                + (float)std::min(clusterDivs, 6) * 12.0f
                                + (float)nGlyphs * 6.0f
                                + (float)bestContrast * 0.22f
                                - bg.spread * 1.4f;

                    if (score > best.score) {
                        best.ok = true;
                        best.score = score;
                        best.bx0 = sxLeft + shift;
                        best.bx1 = sxLeft + shift + candMw;
                        best.by0 = iy0;
                        best.by1 = iy1;
                        best.dividerCnt = clusterDivs;
                        best.bg = candBg;
                        best.runs = cluster;
                        for (auto &r : best.runs) {
                            r.x0 -= shift;
                            r.x1 -= shift;
                        }
                        best.mw = candMw;
                        best.mh = ih;
                        best.fgMask = std::move(candMask);
                    }
                }  // for polarity
            }  // for span
        }
    }
    return best;
}

/* Strict BMW iDrive 7 12.3" CarPlay left-dock verifier:
 * Every CarPlay screen (Fullscreen OR Split-Screen, Day OR Night) displays the
 * CarPlay left dock (x = 1%..6% of width) with colorful rounded app icons in
 * y = 24%..80% (Maps/Music/Phone/etc.). BMW native iDrive menus, MGU Store,
 * and our dark-navy Studio Settings UI have NO colorful CarPlay app icons in
 * that column -> immediately rejected so Settings UI can NEVER flash on HUD! */
bool hasCarPlayLeftDock(const uint8_t *frame, uint32_t fw, uint32_t fh, PixelFormat fmt) {
    const uint32_t x0 = (fw * 12) / 1000;  /* ~23 px on 1920 */
    const uint32_t x1 = (fw * 56) / 1000;  /* ~107 px on 1920 */
    const uint32_t y0 = (fh * 24) / 100;   /* ~172 px on 720 */
    const uint32_t y1 = (fh * 82) / 100;   /* ~590 px on 720 */
    if (x1 <= x0 + 8 || y1 <= y0 + 40) return true;

    int satHits = 0;
    int activeBands = 0;
    const uint32_t bandH = (y1 - y0) / 4;
    for (int b = 0; b < 4; b++) {
        const uint32_t by0 = y0 + (uint32_t)b * bandH;
        const uint32_t by1 = std::min(y1, by0 + bandH);
        int bandSat = 0;
        for (uint32_t y = by0; y < by1; y += 6) {
            for (uint32_t x = x0; x < x1; x += 6) {
                const Rgb p = readPx(frame, fw, x, y, fmt);
                const int hi = std::max(p.r, std::max(p.g, p.b));
                const int lo = std::min(p.r, std::min(p.g, p.b));
                const int sat = hi - lo;
                if (sat >= 42 && hi >= 85) {
                    bandSat++;
                    satHits++;
                }
            }
        }
        if (bandSat >= 6) activeBands++;
    }
    /* At least 1 colorful app icon (>= 14 saturated samples) OR >= 2 bands with color */
    return satHits >= 14 || activeBands >= 2;
}

/* Build anti-aliased achromatic RGBA cutout from the winning lane strip for direct HUD overlay.
 * Outputs PURE neutral white/silver (R = G = B = v) for BOTH dark/frosted cards and daytime
 * white cards, completely eliminating purple/blue/yellow frosted-glass color cast and any
 * BGRA/RGBA channel tint while preserving sharp recommended-white vs non-recommended-gray contrast! */
LaneCutout extractCutout(const uint8_t *frame, uint32_t fw, uint32_t fh,
                         PixelFormat fmt, const StripCandidate &cand) {
    LaneCutout out;
    const uint32_t w = cand.mw;
    const uint32_t h = cand.mh;
    if (w < 16 || h < 14 || cand.bx1 > fw || cand.by1 > fh) return out;
    out.w = w;
    out.h = h;
    out.rgba.assign((size_t)w * h * 4, 0);

    const uint32_t yTopRef = cand.by0 >= 4 ? cand.by0 - 4 : 0;
    const uint32_t yBotRef = std::min(fh - 1, cand.by1 + 3);
    std::vector<int> colBg(w, cand.bg.luma);
    std::vector<Rgb> colBgRgb(w, cand.bg.mean);
    for (uint32_t x = 0; x < w; x++) {
        const Rgb pt = readPx(frame, fw, cand.bx0 + x, yTopRef, fmt);
        const Rgb pb = readPx(frame, fw, cand.bx0 + x, yBotRef, fmt);
        colBgRgb[x] = {
            (uint8_t)(((int)pt.r + (int)pb.r) >> 1),
            (uint8_t)(((int)pt.g + (int)pb.g) >> 1),
            (uint8_t)(((int)pt.b + (int)pb.b) >> 1)
        };
        colBg[x] = lumaOf(colBgRgb[x]);
    }

    int bestRunContrast = 38;
    for (const auto &r : cand.runs) {
        if (r.p85Contrast > bestRunContrast) bestRunContrast = r.p85Contrast;
    }
    /* Per-lane uniform active map: avoids frosted-glass vertical gradients slicing
     * a dim non-recommended arrow into a bright white head + dim gray stem! */
    std::vector<uint8_t> colActive(w, 0);
    for (const auto &r : cand.runs) {
        if (r.p85Contrast >= (int)((float)bestRunContrast * 0.72f)) {
            const uint32_t x0 = r.x0 > 3 ? r.x0 - 3 : 0;
            const uint32_t x1 = std::min(w, r.x1 + 3);
            for (uint32_t x = x0; x < x1; x++) colActive[x] = 1;
        }
    }

    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            const Rgb p = readPx(frame, fw, cand.bx0 + x, cand.by0 + y, fmt);
            const int lum = lumaOf(p);
            const int dl = cand.bg.darkOnLight ? (colBg[x] - lum) : (lum - colBg[x]);
            const int cd = (dl >= 8) ? colorDist(p, colBgRgb[x]) : 0;
            const int strength = std::max(dl, (cd * 185) >> 8);
            int a = 0;
            if (strength > 18) {
                a = std::min(255, ((strength - 18) * 255) / 28);
            }
            const size_t o = ((size_t)y * w + x) * 4;
            if (a > 0) {
                /* Uniform per-lane luminance: recommended lane = pure crisp white (255),
                 * non-recommended lane / divider = uniform neutral dim silver (148). */
                const bool activeLane = (colActive[x] != 0);
                const uint8_t v = activeLane ? 255 : 148;
                const int outA = activeLane ? a : ((a * 178) >> 8);
                out.rgba[o + 0] = v;
                out.rgba[o + 1] = v;
                out.rgba[o + 2] = v;
                out.rgba[o + 3] = (uint8_t)outA;
            }
        }
    }
    out.hash = fnv1a(out.rgba.data(), out.rgba.size());
    return out;
}

}  // namespace

void AmapLaneDetector::reset() {
    missStreak_ = 0;
    confirmStreak_ = 0;
    lastGood_ = DetectionResult{};
}

DetectionResult AmapLaneDetector::detect(const uint8_t *frame, uint32_t fw, uint32_t fh,
                                         PixelFormat fmt) {
    DetectionResult res;
    if (!frame || fw < 320 || fh < 180) return res;

    /* Reject non-CarPlay screens immediately (BMW Settings UI, MGU Store, home menu, RVC) */
    if (!hasCarPlayLeftDock(frame, fw, fh, fmt)) {
        missStreak_ = 0;
        confirmStreak_ = 0;
        lastGood_ = DetectionResult{};
        res.zoneName = "none";
        res.diag = "not_carplay";
        return res;
    }

    /* Strict lane-strip ROIs (skip turn-card headline above AND CarPlay Music card below!)
     * - split_right: bottom lane sub-bar of CarPlay Split-Screen top-right card (y=38%..49.5%, real bars at y=285..335; Music card starts at y>=341)
     * - full_left:   bottom lane strip of CarPlay Full-Screen top-left turn card (y=24%..50%) */
    static const Roi kRois[2] = {
        {"split_right", 0.46f, 0.38f, 0.96f, 0.495f, true},
        {"full_left",   0.05f, 0.24f, 0.54f, 0.50f,  true},
    };

    StripCandidate winner;
    const char *winZone = "none";
    for (int i = 0; i < 2; i++) {
        StripCandidate c = findLaneStripInRoi(frame, fw, fh, fmt, kRois[i]);
        if (c.ok && c.score > winner.score) {
            winner = std::move(c);
            winZone = kRois[i].name;
        }
    }

    if (!winner.ok) {
        confirmStreak_ = 0;
        if (lastGood_.active && ++missStreak_ <= 3) {
            return lastGood_;
        }
        lastGood_ = DetectionResult{};
        res.zoneName = "none";
        res.diag = "no_lane_strip";
        return res;
    }

    /* Require 2 consecutive hits when transitioning inactive -> active to eliminate
     * any 1-frame transient animation flash when switching CID screens. */
    if (!lastGood_.active && ++confirmStreak_ < 2) {
        res.zoneName = "none";
        res.diag = "confirming_lane_strip";
        return res;
    }

    int maxContrast = 0;
    for (const auto &r : winner.runs) {
        if (r.p85Contrast > maxContrast) maxContrast = r.p85Contrast;
    }

    res.active = true;
    res.appName = "amap";
    res.zoneName = winZone;
    res.hasUnclassified = false;
    for (const auto &r : winner.runs) {
        GlyphShape gs = analyzeGlyph(winner.fgMask, winner.mw, winner.mh, r, maxContrast);
        res.lanes.push_back(gs.glyph);
        if (gs.glyph.unclassified) {
            res.hasUnclassified = true;
        } else {
            if (!res.spec.empty()) res.spec.push_back('|');
            res.spec += gs.glyph.dirs;
            if (gs.glyph.recommended) res.spec.push_back('*');
        }
    }
    res.cutout = extractCutout(frame, fw, fh, fmt, winner);

    char dbuf[220];
    std::snprintf(dbuf, sizeof(dbuf), "zone=%s%s rect=%u,%u,%ux%u bg=%d(spr=%.1f) n=%u unclass=%u spec=%s",
                  winZone, winner.bg.darkOnLight ? "(light)" : "",
                  winner.bx0, winner.by0, winner.mw, winner.mh,
                  winner.bg.luma, winner.bg.spread, (unsigned)res.lanes.size(),
                  res.hasUnclassified ? 1u : 0u, res.spec.c_str());
    res.diag = dbuf;

    missStreak_ = 0;
    lastGood_ = res;
    return res;
}

}  // namespace g38_vision
