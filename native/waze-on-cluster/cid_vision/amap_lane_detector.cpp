// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 BMW G38 ID7 HUD Mod Contributors
//
// Clean-room Amap / CarPlay CID lane-guidance detector & classifier.
// Written from first principles for BMW G38 iDrive 7 1920x720 center captures.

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
};

struct BgStats {
    Rgb mean;
    int luma;
    float spread;
    bool valid;
};

/* Estimate uniform card background color from horizontal sample rows inside [rx0..rx1]. */
BgStats sampleStripBg(const uint8_t *frame, uint32_t fw, uint32_t fh, PixelFormat fmt,
                      uint32_t rx0, uint32_t rx1, uint32_t yTop, uint32_t yBot) {
    BgStats out{{0, 0, 0}, 0, 999.0f, false};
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
    /* Reject overly bright daytime map backgrounds or noisy non-card regions */
    out.valid = (out.luma <= 145 && out.spread <= 24.0f);
    return out;
}

struct CardSpan {
    uint32_t x0, x1;
    BgStats bg;
};

/* Find all horizontally uniform card strips (>= 180px) inside [rx0..rx1] on row yTop,
 * verifying the same color continues on row yBot (prevents an empty flat map area next to
 * a turn card from shadowing the actual card span!). */
std::vector<CardSpan> findCardSpans(const uint8_t *frame, uint32_t fw, uint32_t fh, PixelFormat fmt,
                                    uint32_t rx0, uint32_t rx1, uint32_t yTop, uint32_t yBot) {
    std::vector<CardSpan> spans;
    if (rx1 <= rx0 + 180 || yBot >= fh) return spans;

    uint32_t x = rx0;
    while (x + 180 <= rx1) {
        const Rgb seed = readPx(frame, fw, x, yTop, fmt);
        const int sLum = lumaOf(seed);
        if (sLum > 148) { x += 8; continue; }
        uint32_t ex = x + 4;
        int bad = 0;
        while (ex < rx1) {
            const Rgb p = readPx(frame, fw, ex, yTop, fmt);
            if (colorDist(p, seed) <= 16) {
                bad = 0;
            } else {
                if (++bad >= 3) break;
            }
            ex += 4;
        }
        const uint32_t runEnd = (ex > (uint32_t)(bad * 4)) ? (ex - bad * 4) : x;
        if (runEnd > x + 180) {
            const BgStats bg = sampleStripBg(frame, fw, fh, fmt, x + 10, runEnd - 10, yTop, yBot);
            if (bg.valid) {
                spans.push_back({x, runEnd, bg});
            }
        }
        x = std::max(x + 8, ex);
    }
    return spans;
}
struct ColumnRun {
    uint32_t x0, x1;
    uint32_t y0, y1;
    uint32_t ink;
    int p85Luma;
    bool isDivider;
};

/* Classify a single lane glyph inside [x0..x1, y0..y1] of the binary foreground mask. */
LaneGlyph classifyGlyph(const std::vector<uint8_t> &fgMask, uint32_t mw, uint32_t mh,
                        const ColumnRun &run, int maxLuma) {
    LaneGlyph g;
    g.x0 = run.x0;
    g.x1 = run.x1;
    g.recommended = (run.p85Luma >= (int)(maxLuma * 0.80f));

    const uint32_t gw = run.x1 > run.x0 ? (run.x1 - run.x0) : 1;
    const uint32_t gh = run.y1 > run.y0 ? (run.y1 - run.y0) : 1;
    if (gw < 5 || gh < 14) {
        g.unclassified = true;
        return g;
    }

    auto pxAt = [&](uint32_t lx, uint32_t ly) -> bool {
        const uint32_t gx = run.x0 + lx;
        const uint32_t gy = run.y0 + ly;
        if (gx >= mw || gy >= mh) return false;
        return fgMask[(size_t)gy * mw + gx] != 0;
    };

    /* 1. Compute 3x3 normalized zone ink densities + horizontal stroke crossings */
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
            const bool on = pxAt(lx, ly);
            if (on) {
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
        if (ly < (gh * 40) / 100 && rowCnt > topMaxRowW) topMaxRowW = rowCnt;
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

    /* 2. Detect non-arrow Chinese text / special symbols such as 可变车道 (variable lane) */
    if (multiRunRows >= (int)(gh * 0.22f) || (fillRatio > 0.44f && multiRunRows >= 3)) {
        g.unclassified = true;
        return g;
    }

    /* 3. Pure Straight Arrow: symmetric vertical stem in lower half + wider pointed arrowhead at top.
     *    Require topMaxRowW >= botMaxRowW * 1.45 so plain digits like '1' or bars '|' never match S! */
    const float lrSym = totalInk > 0 ? (float)std::abs(leftHalfInk - rightHalfInk) / (float)totalInk : 1.0f;
    const float midBandArea = (float)std::max<uint32_t>(1, ((gh * 36) / 100) * ((gw * 28) / 100));
    const float midLeftDen = (float)midLeftWingInk / midBandArea;
    const float midRightDen = (float)midRightWingInk / midBandArea;
    const bool hasPointedHead = (topMaxRowW >= (int)(botMaxRowW * 1.45f) && topTipW < topMaxRowW);

    if (hasPointedHead && aspect < 0.68f && lrSym < 0.18f && botMaxRowW <= (int)(gw * 0.46f) &&
        d[0][1] > 0.25f && d[1][1] > 0.25f && d[2][1] > 0.22f &&
        midLeftDen < 0.14f && midRightDen < 0.14f) {
        g.dirs = "S";
        return g;
    }

    bool hasU = false, hasL = false, hasR = false, hasS = false;

    const bool rightTrunk = (d[2][2] > 0.18f || (d[2][1] > 0.20f && botRightInk > botLeftInk * 2));
    const bool leftTrunk  = (d[2][0] > 0.18f || (d[2][1] > 0.20f && botLeftInk > botRightInk * 2));
    const bool topArch    = (d[0][1] > 0.24f && (d[0][0] > 0.12f || d[0][2] > 0.12f));

    /* Check downward arrow head on lower-left (U-turn & Left+U-turn) */
    int lowLeftWidthMax = 0;
    for (uint32_t ly = (gh * 45) / 100; ly < (gh * 88) / 100; ly++) {
        int cnt = 0;
        for (uint32_t lx = 0; lx < (gw * 55) / 100; lx++) {
            if (pxAt(lx, ly)) cnt++;
        }
        if (cnt > lowLeftWidthMax) lowLeftWidthMax = cnt;
    }
    const bool leftDownHead = (d[1][0] > 0.20f && d[2][0] > 0.08f && lowLeftWidthMax >= (int)(gw * 0.22f));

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
        if (topLeftArmRows >= (int)(gh * 0.10f) && d[0][0] > 0.18f) {
            hasL = true;
        }
    }

    if (!hasU) {
        /* Top peak check (straight head narrows toward y=0 at center) */
        int topEdgeCenter = 0;
        for (uint32_t ly = 0; ly < (gh * 15) / 100; ly++) {
            for (uint32_t lx = (gw * 30) / 100; lx < (gw * 70) / 100; lx++) {
                if (pxAt(lx, ly)) topEdgeCenter++;
            }
        }
        const float topTipDen = (float)topEdgeCenter / (float)std::max<uint32_t>(1, ((gh * 15) / 100) * ((gw * 40) / 100));

        const bool strongLeftArm  = !leftTrunk  && (midLeftDen >= 0.18f || (d[0][0] > 0.22f && d[1][0] > 0.18f));
        const bool strongRightArm = !rightTrunk && (midRightDen >= 0.18f || (d[0][2] > 0.22f && d[1][2] > 0.18f));

        /* Pure Left turn: bottom trunk on right, strong upper-left arm, no top-center straight spike */
        if (strongLeftArm && !strongRightArm && rightTrunk && topTipDen < 0.22f) {
            hasL = true;
        }
        /* Pure Right turn: bottom trunk on left, strong upper-right arm, no top-center straight spike */
        else if (strongRightArm && !strongLeftArm && leftTrunk && topTipDen < 0.22f) {
            hasR = true;
        }
        else {
            if (hasPointedHead && topTipDen >= 0.16f && d[1][1] >= 0.18f) hasS = true;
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
    return g;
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

/* Search one candidate ROI for a horizontal lane-guidance strip. */
StripCandidate findLaneStripInRoi(const uint8_t *frame, uint32_t fw, uint32_t fh,
                                  PixelFormat fmt, const Roi &roi) {
    StripCandidate best;
    const uint32_t rx0 = (uint32_t)(fw * roi.x0);
    const uint32_t ry0 = (uint32_t)(fh * roi.y0);
    const uint32_t rx1 = std::min(fw, (uint32_t)(fw * roi.x1));
    const uint32_t ry1 = std::min(fh, (uint32_t)(fh * roi.y1));
    if (rx1 <= rx0 + 120 || ry1 <= ry0 + 48) return best;

    /* Slide candidate strip bands vertically (Amap lane rows on 720p are 42..60 px tall;
     * never 70px huge turn-distance headline rows!) */
    const uint32_t stripHeights[2] = {44, 58};
    for (int hi = 0; hi < 2; hi++) {
        const uint32_t sh = stripHeights[hi];
        if (ry0 + sh + 6 >= ry1) continue;
        for (uint32_t y0 = ry0; y0 + sh + 6 < ry1; y0 += 8) {
            const uint32_t y1 = y0 + sh;
            /* Inspect every uniform card strip horizontally inside [rx0..rx1] */
            const auto spans = findCardSpans(frame, fw, fh, fmt, rx0, rx1, y0, y1);
            for (const auto &span : spans) {
            const BgStats &bg = span.bg;
            const uint32_t sxLeft = span.x0 + 6;
            const uint32_t sxRight = span.x1 - 6;
            if (sxRight <= sxLeft + 140) continue;

            /* Build per-column foreground pixel count across the interior rows of this card */
            const uint32_t iy0 = y0 + 4;
            const uint32_t iy1 = y1 - 4;
            const uint32_t ih = iy1 - iy0;
            const uint32_t iw = sxRight - sxLeft;
            std::vector<uint8_t> mask((size_t)iw * ih, 0);
            std::vector<uint16_t> colCnt(iw, 0);
            std::vector<int> colMaxLuma(iw, 0);

            for (uint32_t ly = 0; ly < ih; ly++) {
                const uint32_t y = iy0 + ly;
                for (uint32_t lx = 0; lx < iw; lx++) {
                    const Rgb p = readPx(frame, fw, sxLeft + lx, y, fmt);
                    const int lum = lumaOf(p);
                    const int dl = lum - bg.luma;
                    const int cd = colorDist(p, bg.mean);
                    /* Sensitive threshold preserves dim gray non-recommended arrows & 可变车道 */
                    if (dl >= 18 || (dl >= 10 && cd >= 22)) {
                        mask[(size_t)ly * iw + lx] = 1;
                        colCnt[lx]++;
                        if (lum > colMaxLuma[lx]) colMaxLuma[lx] = lum;
                    }
                }
            }

            /* Segment contiguous X runs with active foreground ink */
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

                /* Find tight vertical extent & p85 luminance of this run */
                uint32_t gy0 = ih, gy1 = 0;
                std::vector<int> lumas;
                lumas.reserve(inkSum);
                for (uint32_t y = 0; y < ih; y++) {
                    for (uint32_t x = sx0; x < sx1; x++) {
                        if (!mask[(size_t)y * iw + x]) continue;
                        if (y < gy0) gy0 = y;
                        if (y + 1 > gy1) gy1 = y + 1;
                        lumas.push_back(lumaOf(readPx(frame, fw, sxLeft + x, iy0 + y, fmt)));
                    }
                }
                if (gy1 <= gy0 + 12) continue;
                std::sort(lumas.begin(), lumas.end());
                const int p85 = lumas[(lumas.size() * 85) / 100];
                const bool isDiv = (rw <= 5 && (gy1 - gy0) >= (ih * 45) / 100);
                rawRuns.push_back({sx0, sx1, gy0, gy1, inkSum, p85, isDiv});
            }

            /* Filter out thin vertical dashed dividers to inspect actual lane arrow glyphs */
            std::vector<ColumnRun> glyphs;
            int dividerCnt = 0;
            for (const auto &r : rawRuns) {
                if (r.isDivider) { dividerCnt++; continue; }
                const uint32_t rw = r.x1 - r.x0;
                const uint32_t rh = r.y1 - r.y0;
                if (rw >= 6 && rw <= 54 && rh >= 16 && rh <= 44 && rh <= ih - 2) {
                    glyphs.push_back(r);
                }
            }
            if (glyphs.size() < 2 || glyphs.size() > 7) continue;

            /* Find the tightest contiguous horizontal cluster of 2..7 lane arrows */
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
            if (cluster.size() < 2 || cluster.size() > 7) continue;

            /* Verify clean background flanks AND horizontal centering inside the turn card!
             * Turn-card distance ("1.5 公里") & street-name ("进入 晨晖大桥") text lines are
             * ALWAYS left-aligned, whereas Amap lane guidance strips are ALWAYS centered! */
            const uint32_t cx0 = cluster.front().x0;
            const uint32_t cx1 = cluster.back().x1;
            const uint32_t cw = cx1 - cx0;
            if (cw < 40 || cw > (uint32_t)(iw * 0.85f)) continue;
            if (cx0 < 14 || cx1 + 14 > iw) continue;
            const float clusterMid = 0.5f * (float)(cx0 + cx1);
            const float cardMid = 0.5f * (float)iw;
            if (std::fabs(clusterMid - cardMid) > (float)iw * 0.16f) continue;

            /* Count dividers specifically inside/adjacent to the winning cluster */
            int clusterDivs = 0;
            for (const auto &r : rawRuns) {
                if (r.isDivider && r.x1 + 12 >= cx0 && r.x0 <= cx1 + 12) clusterDivs++;
            }

            /* Verify at least one bright recommended arrow exists (luma >= bg + 42) */
            int bestP85 = 0;
            for (const auto &g : cluster) {
                if (g.p85Luma > bestP85) bestP85 = g.p85Luma;
            }
            if (bestP85 < bg.luma + 42) continue;

            /* Pre-classify glyphs inside candidate to reject non-lane text headers (e.g. "1.5 公里" / "进入 晨晖大桥")!
             * Require EITHER >= 2 real directional arrows (and classified >= unclassified)
             * OR >= 2 vertical dashed lane dividers separating uniform lane icons (e.g. all-可变车道)! */
            const uint32_t shift = (cx0 > 10 ? cx0 - 10 : 0);
            const uint32_t candMw = std::min(iw, cx1 + 10) - shift;
            std::vector<uint8_t> candMask((size_t)candMw * ih, 0);
            for (uint32_t y = 0; y < ih; y++) {
                std::memcpy(&candMask[(size_t)y * candMw], &mask[(size_t)y * iw + shift], candMw);
            }
            int clsCnt = 0, unclsCnt = 0;
            for (const auto &r : cluster) {
                ColumnRun rr = r;
                rr.x0 -= shift;
                rr.x1 -= shift;
                const LaneGlyph lg = classifyGlyph(candMask, candMw, ih, rr, bestP85);
                if (lg.unclassified) unclsCnt++; else clsCnt++;
            }
            const bool validArrows = (clsCnt >= 2 && clsCnt >= unclsCnt);
            const bool validDividedVars = (clusterDivs >= 2 && (int)cluster.size() >= 2 && unclsCnt >= 1);
            if (!validArrows && !validDividedVars) continue;

            /* Score candidate: favor clean low-spread card bg, real directional arrows, dividers & tight centering */
            float score = (float)clsCnt * 18.0f
                        + (float)std::min(clusterDivs, 6) * 12.0f
                        + (float)cluster.size() * 6.0f
                        + (float)(bestP85 - bg.luma) * 0.20f
                        - bg.spread * 1.8f;

            if (score > best.score) {
                best.ok = true;
                best.score = score;
                best.bx0 = sxLeft + shift;
                best.bx1 = sxLeft + shift + candMw;
                best.by0 = iy0;
                best.by1 = iy1;
                best.dividerCnt = clusterDivs;
                best.bg = bg;
                best.runs = cluster;
                for (auto &r : best.runs) {
                    r.x0 -= shift;
                    r.x1 -= shift;
                }
                best.mw = candMw;
                best.mh = ih;
                best.fgMask = std::move(candMask);
            }
            }  // for span
        }
    }
    return best;
}

/* Build anti-aliased RGBA cutout from the winning lane strip for direct HUD overlay. */
LaneCutout extractCutout(const uint8_t *frame, uint32_t fw, uint32_t fh,
                         PixelFormat fmt, const StripCandidate &cand) {
    LaneCutout out;
    const uint32_t w = cand.mw;
    const uint32_t h = cand.mh;
    if (w < 16 || h < 14 || cand.bx1 > fw || cand.by1 > fh) return out;
    out.w = w;
    out.h = h;
    out.rgba.assign((size_t)w * h * 4, 0);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            const Rgb p = readPx(frame, fw, cand.bx0 + x, cand.by0 + y, fmt);
            const int lum = lumaOf(p);
            const int dl = lum - cand.bg.luma;
            const int cd = colorDist(p, cand.bg.mean);
            const int strength = std::max(dl, (cd * 190) >> 8);
            int a = 0;
            if (strength > 18) {
                a = std::min(255, ((strength - 18) * 255) / 30);
            }
            const size_t o = ((size_t)y * w + x) * 4;
            if (a > 0) {
                /* Preserve bright white active arrows crisp & boost dim gray lanes slightly for HUD readability */
                const int boost = (lum < 175) ? 46 : 16;
                out.rgba[o + 0] = clampU8((int)p.r + boost);
                out.rgba[o + 1] = clampU8((int)p.g + boost);
                out.rgba[o + 2] = clampU8((int)p.b + boost);
                out.rgba[o + 3] = (uint8_t)a;
            }
        }
    }
    out.hash = fnv1a(out.rgba.data(), out.rgba.size());
    return out;
}

}  // namespace

void AmapLaneDetector::reset() {
    missStreak_ = 0;
    lastGood_ = DetectionResult{};
}

DetectionResult AmapLaneDetector::detect(const uint8_t *frame, uint32_t fw, uint32_t fh,
                                         PixelFormat fmt) {
    DetectionResult res;
    if (!frame || fw < 320 || fh < 180) return res;

    /* Strict lane-strip ROIs (skip turn-card headline text rows above!)
     * - split_right: lighter bottom lane sub-bar of CarPlay Split-Screen top-right card (y=38%..56%)
     * - full_left:   bottom lane strip of CarPlay Full-Screen top-left turn card (y=26.5%..44%) */
    static const Roi kRois[2] = {
        {"split_right", 0.46f, 0.38f, 0.96f, 0.56f},
        {"full_left",   0.05f, 0.265f, 0.52f, 0.44f},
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
        if (lastGood_.active && ++missStreak_ <= 3) {
            return lastGood_;
        }
        lastGood_ = DetectionResult{};
        res.zoneName = "none";
        res.diag = "no_lane_strip";
        return res;
    }

    int maxLuma = 0;
    for (const auto &r : winner.runs) {
        if (r.p85Luma > maxLuma) maxLuma = r.p85Luma;
    }

    res.active = true;
    res.appName = "amap";
    res.zoneName = winZone;
    res.hasUnclassified = false;
    for (const auto &r : winner.runs) {
        LaneGlyph g = classifyGlyph(winner.fgMask, winner.mw, winner.mh, r, maxLuma);
        res.lanes.push_back(g);
        if (g.unclassified) {
            res.hasUnclassified = true;
        } else {
            if (!res.spec.empty()) res.spec.push_back('|');
            res.spec += g.dirs;
            if (g.recommended) res.spec.push_back('*');
        }
    }
    res.cutout = extractCutout(frame, fw, fh, fmt, winner);

    char dbuf[200];
    std::snprintf(dbuf, sizeof(dbuf), "zone=%s rect=%u,%u,%ux%u bg=%d(spr=%.1f) n=%u unclass=%u spec=%s",
                  winZone, winner.bx0, winner.by0, winner.mw, winner.mh,
                  winner.bg.luma, winner.bg.spread, (unsigned)res.lanes.size(),
                  res.hasUnclassified ? 1u : 0u, res.spec.c_str());
    res.diag = dbuf;

    missStreak_ = 0;
    lastGood_ = res;
    return res;
}

}  // namespace g38_vision
