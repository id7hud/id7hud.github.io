// SPDX-License-Identifier: GPL-3.0-or-later
/* hud_lane_extract.h - Live CarPlay junction lane-guidance sign extractor.
 *
 * Chinese navigation apps over CarPlay (AMap / Baidu Maps / Apple Maps) render
 * the real junction lane-guidance strip (solid white outer borders |, dashed
 * lane dividers :, bold white/grey single & compound arrows such as left+U-turn)
 * directly in the lower-center area of the 1088x480 cluster map stream.
 *
 * This header locates that exact sign box in a decoded YUV 4:2:0 atlas frame
 * (yuv_atlas.h layout: W*H Y plane followed by H/2 rows of [U (W/2) | V (W/2)]),
 * verifies it against strict geometric & monochrome criteria so ordinary day or
 * night map roads never trigger false positives, and converts the cropped box
 * into a crisp, background-free transparent RGBA overlay ready for the BMW HUD
 * reserved speed-right ground-arrow zone. */
#ifndef WOC_HUD_LANE_EXTRACT_H
#define WOC_HUD_LANE_EXTRACT_H

#include <stdint.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <vector>

namespace woc {

struct LaneBoxRect {
    int x = 0, y = 0, w = 0, h = 0;
    bool valid() const { return w > 0 && h > 0; }
};

namespace lane_detail {

inline uint8_t sample_y(const uint8_t *yuv, int w, int x, int y)
{
    return yuv[(size_t)y * (size_t)w + (size_t)x];
}

inline void sample_uv(const uint8_t *yuv, int w, int h, int x, int y, int *u, int *v)
{
    const size_t y_bytes = (size_t)w * (size_t)h;
    const size_t row = y_bytes + (size_t)(y >> 1) * (size_t)w;
    const int hw = w >> 1;
    const int cx = x >> 1;
    *u = (int)yuv[row + (size_t)cx] - 128;
    *v = (int)yuv[row + (size_t)hw + (size_t)cx] - 128;
}

inline bool is_dark_neutral(uint8_t Y, int u, int v)
{
    return Y <= 56 && std::abs(u) <= 22 && std::abs(v) <= 22;
}

inline bool is_bright_neutral(uint8_t Y, int u, int v)
{
    return Y >= 86 && std::abs(u) <= 32 && std::abs(v) <= 32;
}

inline bool is_vivid_color(int u, int v)
{
    return std::abs(u) > 36 || std::abs(v) > 36;
}

inline void palette_rgb(unsigned idx, uint8_t *r, uint8_t *g, uint8_t *b)
{
    static const uint8_t kPal[6][3] = {
        {255, 255, 255},  /* 0 White */
        {92, 225, 255},   /* 1 Ice Blue */
        {56, 242, 140},   /* 2 Green */
        {255, 179, 44},   /* 3 Amber */
        {255, 232, 74},   /* 4 Yellow */
        {255, 90, 82},    /* 5 M Red */
    };
    const unsigned i = idx < 6 ? idx : 0;
    *r = kPal[i][0];
    *g = kPal[i][1];
    *b = kPal[i][2];
}

}  // namespace lane_detail

/* Locate a CarPlay lane-guidance sign box in a YUV 4:2:0 atlas frame (w x h).
 * Returns true and fills *out if a genuine lane-guidance box is found. */
inline bool detect_carplay_lane_box(const uint8_t *yuv, int w, int h, LaneBoxRect *out)
{
    if (!yuv || w < 320 || h < 200 || (w & 1) || (h & 1))
        return false;

    const int cx_mid = w / 2;
    const int x_lo = std::max(8, w * 18 / 100);
    const int x_hi = std::min(w - 9, w * 82 / 100);
    /* Lower-center ROI where CarPlay AMap / Baidu / Apple Maps place the lane bar. */
    const int y_lo = std::max(8, h * 48 / 100);
    const int y_hi = std::min(h - 3, h - 2);
    const int min_bw = std::max(84, w * 8 / 100);
    const int max_bw = std::min(x_hi - x_lo, w * 48 / 100);
    const int min_bh = std::max(40, h * 8 / 100);
    const int max_bh = std::min(112, h * 24 / 100);

    struct Cand {
        int x0, x1, y0, y1;
        int score;
    };
    std::vector<Cand> cands;

    /* Evaluate a candidate vertical band [y0, y1] by locating the outermost
     * solid vertical white side-border columns (|) bounding a pitch-black
     * monochrome lane-arrow interior. */
    auto eval_band = [&](int y0, int y1) {
        const int bh = y1 - y0 + 1;
        if (bh < min_bh || bh > max_bh)
            return;
        const int iy0 = y0 + std::max(3, bh / 9);
        const int iy1 = y1 - std::max(3, bh / 9);
        const int ih = iy1 - iy0 + 1;
        if (ih < 18)
            return;

        const int span = x_hi - x_lo + 1;
        std::vector<int> col_bright((size_t)span, 0);
        std::vector<int> col_dark((size_t)span, 0);
        for (int x = x_lo; x <= x_hi; x++) {
            int bc = 0, dc = 0;
            for (int y = iy0; y <= iy1; y++) {
                const uint8_t Y = lane_detail::sample_y(yuv, w, x, y);
                int u = 0, v = 0;
                lane_detail::sample_uv(yuv, w, h, x, y, &u, &v);
                if (lane_detail::is_bright_neutral(Y, u, v)) bc++;
                else if (lane_detail::is_dark_neutral(Y, u, v)) dc++;
            }
            col_bright[(size_t)(x - x_lo)] = bc;
            col_dark[(size_t)(x - x_lo)] = dc;
        }

        /* Locate solid vertical white side borders (|): >= 60% vertical bright
         * coverage within a 3-px wide column neighborhood, with pitch-black
         * lane interior immediately inside them. */
        const int solid_thr = (ih * 60) / 100;
        std::vector<int> solid_xs;
        for (int x = x_lo; x <= x_hi; x++) {
            int bc = 0;
            for (int y = iy0; y <= iy1; y++) {
                bool hit = false;
                for (int dx = -1; dx <= 1 && !hit; dx++) {
                    const int xx = x + dx;
                    if (xx < x_lo || xx > x_hi) continue;
                    const uint8_t Y = lane_detail::sample_y(yuv, w, xx, y);
                    int u = 0, v = 0;
                    lane_detail::sample_uv(yuv, w, h, xx, y, &u, &v);
                    if (lane_detail::is_bright_neutral(Y, u, v)) hit = true;
                }
                if (hit) bc++;
            }
            if (bc >= solid_thr)
                solid_xs.push_back(x);
        }
        if (solid_xs.size() < 2)
            return;

        /* Group adjacent solid columns into distinct vertical bars. */
        struct VBar { int x0, x1; };
        std::vector<VBar> bars;
        for (int sx : solid_xs) {
            if (bars.empty() || sx > bars.back().x1 + 6)
                bars.push_back(VBar{sx, sx});
            else
                bars.back().x1 = sx;
        }
        if (bars.size() < 2)
            return;

        /* Test centered (left_bar, right_bar) pairs.
         * Note: on bright daytime maps, the bright map outside the box merges with the
         * solid vertical white border into a wide bright run; clamp to the inner <= 8 px
         * edge adjacent to the dark box interior so daytime map never bleeds into the crop! */
        for (size_t i = 0; i < bars.size(); i++) {
            const int lx_in = bars[i].x1;
            const int lx = std::max(bars[i].x0, lx_in - 8);
            /* Verify dark interior immediately to the right of left bar. */
            int dark_r = 0;
            for (int dx = 2; dx <= 16 && lx_in + dx <= x_hi; dx++) {
                if (col_dark[(size_t)(lx_in + dx - x_lo)] * 100 >= ih * 48)
                    dark_r++;
            }
            if (dark_r < 2)
                continue;
            for (size_t j = bars.size(); j-- > i + 1;) {
                const int rx_in = bars[j].x0;
                const int rx = std::min(bars[j].x1, rx_in + 8);
                const int bw = rx - lx + 1;
                if (bw < min_bw) break;
                if (bw > max_bw) continue;
                const int mid = (lx + rx) / 2;
                /* Real CarPlay AMap/Baidu lane bar is always horizontally centered. */
                if (std::abs(mid - cx_mid) > std::max(36, w / 20))
                    continue;
                /* Reject candidates containing a wide solid bright block (map bleed). */
                int bright_run = 0, max_bright_run = 0;
                for (int x = lx_in + 2; x <= rx_in - 2; x++) {
                    if (col_bright[(size_t)(x - x_lo)] * 100 >= ih * 70) {
                        bright_run++;
                        if (bright_run > max_bright_run) max_bright_run = bright_run;
                    } else {
                        bright_run = 0;
                    }
                }
                if (max_bright_run > 22)
                    continue;
                /* Verify dark interior immediately to the left of right bar. */
                int dark_l = 0;
                for (int dx = 2; dx <= 16 && rx_in - dx >= x_lo; dx++) {
                    if (col_dark[(size_t)(rx_in - dx - x_lo)] * 100 >= ih * 48)
                        dark_l++;
                }
                if (dark_l < 2)
                    continue;

                /* Tighten y0/y1 vertically to exact top & bottom box borders AND REQUIRE
                 * BOTH crisp straight horizontal borders (a 3D dark road NEVER has
                 * straight bright horizontal top & bottom frame lines!). */
                int ty0 = y0, ty1 = y1;
                const int inner_w = std::max(1, (rx_in - lx_in) / 2);
                auto row_is_border = [&](int y) {
                    int bc = 0, dc = 0;
                    for (int x = lx_in + 2; x <= rx_in - 2; x += 2) {
                        uint8_t best_y = 0;
                        bool any_bright = false;
                        for (int dy = -2; dy <= 2; dy++) {
                            const int yy = std::max(0, std::min(h - 1, y + dy));
                            const uint8_t Y = lane_detail::sample_y(yuv, w, x, yy);
                            int u = 0, v = 0;
                            lane_detail::sample_uv(yuv, w, h, x, yy, &u, &v);
                            if (lane_detail::is_bright_neutral(Y, u, v)) {
                                any_bright = true;
                                if (Y > best_y) best_y = Y;
                            }
                        }
                        if (any_bright) {
                            bc++;
                        } else {
                            const uint8_t Y = lane_detail::sample_y(yuv, w, x, y);
                            int u = 0, v = 0;
                            lane_detail::sample_uv(yuv, w, h, x, y, &u, &v);
                            if (lane_detail::is_dark_neutral(Y, u, v)) dc++;
                        }
                    }
                    return bc * 100 >= inner_w * 70 && dc * 100 < inner_w * 25;
                };
                bool found_top = false, found_bot = false;
                for (int y = std::max(0, y0 - 2); y <= y0 + (y1 - y0) / 3; y++) {
                    if (row_is_border(y)) { ty0 = y; found_top = true; break; }
                }
                for (int y = std::min(h - 1, y1 + 2); y >= y1 - (y1 - y0) / 3; y--) {
                    if (row_is_border(y)) { ty1 = y; found_bot = true; break; }
                }
                if (!found_top || !found_bot)
                    continue;
                const int tbh = ty1 - ty0 + 1;
                if (tbh < min_bh || tbh > max_bh)
                    continue;
                const float aspect = (float)bw / (float)tbh;
                if (aspect < 1.50f || aspect > 8.5f)
                    continue;

                /* Interior monochrome & pitch-black verification inside [lx_in+2, rx_in-2] x [ty0+5, ty1-5].
                 * Rejects 3D slate-grey asphalt roads (avg_dark ~50..85) and any box containing
                 * green/cyan/blue/yellow navigation route pixels (vivid_px > 2%). */
                const int c_iy0 = ty0 + std::max(4, tbh / 8);
                const int c_iy1 = ty1 - std::max(4, tbh / 8);
                int dark_px = 0, bright_px = 0, vivid_px = 0, total_px = 0;
                int sum_dark_y = 0, sum_bright_y = 0;
                for (int y = c_iy0; y <= c_iy1; y += 2) {
                    for (int x = lx_in + 2; x <= rx_in - 2; x += 2) {
                        const uint8_t Y = lane_detail::sample_y(yuv, w, x, y);
                        int u = 0, v = 0;
                        lane_detail::sample_uv(yuv, w, h, x, y, &u, &v);
                        total_px++;
                        if (lane_detail::is_dark_neutral(Y, u, v)) {
                            dark_px++;
                            sum_dark_y += Y;
                        } else if (lane_detail::is_bright_neutral(Y, u, v)) {
                            bright_px++;
                            sum_bright_y += Y;
                        }
                        if (lane_detail::is_vivid_color(u, v))
                            vivid_px++;
                    }
                }
                if (total_px < 120)
                    continue;
                if (dark_px * 100 < total_px * 48)
                    continue;
                if (bright_px * 100 < total_px * 7 || bright_px * 100 > total_px * 48)
                    continue;
                if (vivid_px * 100 > total_px * 2)
                    continue;
                const int avg_dark = sum_dark_y / std::max(1, dark_px);
                const int avg_bright = sum_bright_y / std::max(1, bright_px);
                if (avg_dark > 34 || avg_bright - avg_dark < 78)
                    continue;

                /* Require multiple bright interior columns (lane dividers + arrows). */
                int active_cols = 0;
                for (int x = lx_in + 4; x <= rx_in - 4; x++) {
                    if (col_bright[(size_t)(x - x_lo)] * 100 >= ih * 20)
                        active_cols++;
                }
                if (active_cols < 10)
                    continue;

                const int bx0 = std::max(0, lx - 1);
                const int bx1 = std::min(w - 1, rx + 1);
                const int sc = (avg_bright - avg_dark) * 3 + dark_px - std::abs(mid - cx_mid) * 2 +
                               active_cols * 2;
                cands.push_back(Cand{bx0, bx1, ty0, ty1, sc});
            }
        }
    };

    /* Stage 1: Scan center probe strip (cx_mid +/- 64 px) for dark-interior vertical
     * bands bounded on top & bottom by non-dark border/map rows. Narrow enough for
     * 2-lane bars (~96 px wide) and works identically in day & night modes! */
    const int p_x0 = std::max(x_lo, cx_mid - 64);
    const int p_x1 = std::min(x_hi, cx_mid + 64);
    const int p_cnt = std::max(1, (p_x1 - p_x0) / 2 + 1);
    std::vector<uint8_t> row_dark((size_t)h, 0);
    for (int y = y_lo; y <= y_hi; y++) {
        int dc = 0;
        for (int x = p_x0; x <= p_x1; x += 2) {
            const uint8_t Y = lane_detail::sample_y(yuv, w, x, y);
            int u = 0, v = 0;
            lane_detail::sample_uv(yuv, w, h, x, y, &u, &v);
            if (lane_detail::is_dark_neutral(Y, u, v))
                dc++;
        }
        row_dark[(size_t)y] = (uint8_t)(dc * 100 / p_cnt);
    }

    int band_y0 = -1, gap = 0;
    for (int y = y_lo; y <= y_hi + 1; y++) {
        const bool in_dark = (y <= y_hi) && (row_dark[(size_t)y] >= 36);
        if (in_dark) {
            if (band_y0 < 0) band_y0 = y;
            gap = 0;
        } else if (band_y0 >= 0) {
            gap++;
            if (gap > 2 || y > y_hi) {
                const int band_y1 = y - gap;
                const int bh = band_y1 - band_y0 + 1;
                if (bh >= min_bh && bh <= max_bh) {
                    eval_band(std::max(y_lo, band_y0 - 2), std::min(y_hi, band_y1 + 2));
                } else if (bh > max_bh) {
                    /* Dark night road merged above/below: split on local dark-ratio dips
                     * caused by the box's bright horizontal top/bottom borders. */
                    std::vector<int> splits;
                    splits.push_back(band_y0);
                    for (int sy = band_y0 + 6; sy <= band_y1 - 6; sy++) {
                        if (row_dark[(size_t)sy] < 52 &&
                            row_dark[(size_t)sy] <= row_dark[(size_t)(sy - 3)] &&
                            row_dark[(size_t)sy] <= row_dark[(size_t)(sy + 3)]) {
                            if (splits.empty() || sy - splits.back() >= 10)
                                splits.push_back(sy);
                        }
                    }
                    splits.push_back(band_y1);
                    for (size_t a = 0; a < splits.size(); a++) {
                        for (size_t b = a + 1; b < splits.size(); b++) {
                            const int sh = splits[b] - splits[a] + 1;
                            if (sh >= min_bh && sh <= max_bh)
                                eval_band(splits[a], splits[b]);
                        }
                    }
                }
                band_y0 = -1;
                gap = 0;
            }
        }
    }

    if (cands.empty())
        return false;
    const auto best = std::max_element(cands.begin(), cands.end(),
                                       [](const Cand &a, const Cand &b) { return a.score < b.score; });
    if (out) {
        out->x = best->x0;
        out->y = best->y0;
        out->w = best->x1 - best->x0 + 1;
        out->h = best->y1 - best->y0 + 1;
    }
    return true;
}

/* Convert a detected CarPlay lane box in YUV 4:2:0 into a crisp HUD RGBA sprite
 * (background removed to pure alpha=0 unless dark_plate is set, bright white
 * arrows/lines tinted by arrow_col, non-recommended grey arrows preserved dim). */
inline bool render_extracted_lane_box(const uint8_t *yuv, int w, int h, const LaneBoxRect &box,
                                      std::vector<uint8_t> *rgba, unsigned *out_w, unsigned *out_h,
                                      bool dark_plate, unsigned arrow_col,
                                      unsigned target_h = 56, unsigned max_w = 280)
{
    if (!yuv || !box.valid() || box.x < 0 || box.y < 0 || box.x + box.w > w || box.y + box.h > h)
        return false;

    /* Trim 1 px outer edge if it's bright horizontal frame bleed, keeping solid | side bars. */
    const int sx = box.x;
    const int sy = box.y + 1;
    const int sw = box.w;
    const int sh = std::max(16, box.h - 2);

    /* Estimate dark background floor (25th pct) & bright arrow peak (96th pct) of interior Y. */
    int hist[256] = {};
    int total = 0;
    for (int y = sy + 2; y < sy + sh - 2; y++) {
        for (int x = sx + 2; x < sx + sw - 2; x++) {
            hist[lane_detail::sample_y(yuv, w, x, y)]++;
            total++;
        }
    }
    int bg_y = 24, hi_y = 200;
    int acc = 0;
    for (int v = 0; v < 256; v++) {
        acc += hist[v];
        if (acc * 4 >= total) { bg_y = v; break; }
    }
    acc = 0;
    for (int v = 0; v < 256; v++) {
        acc += hist[v];
        if (acc * 100 >= total * 96) { hi_y = v; break; }
    }
    bg_y = std::min(46, std::max(10, bg_y));
    hi_y = std::max(bg_y + 95, hi_y);

    /* Compute aspect-preserved sprite size, then center it inside a FIXED
     * (max_w x target_h) transparent RGBA canvas so RAMSES updates the HUD
     * image layer in-place (dirty-rect only) with ZERO layer recreate churn! */
    const unsigned cw = (max_w + 3u) & ~3u;
    const unsigned ch = (target_h + 1u) & ~1u;
    unsigned dh = ch;
    unsigned dw = (unsigned)std::lround((double)sw * (double)dh / (double)sh);
    if (dw > cw) {
        dw = cw;
        dh = std::max(28u, (unsigned)std::lround((double)sh * (double)dw / (double)sw));
    }
    dw = std::max(64u, std::min(cw, (dw + 2u) & ~3u));
    dh = std::max(28u, std::min(ch, (dh + 1u) & ~1u));
    const unsigned ox = (cw - dw) / 2;
    const unsigned oy = (ch - dh) / 2;

    uint8_t hi_r = 255, hi_g = 255, hi_b = 255;
    lane_detail::palette_rgb(arrow_col, &hi_r, &hi_g, &hi_b);

    rgba->assign((size_t)cw * (size_t)ch * 4, 0);
    const int cut_lo = bg_y + 18;
    const int cut_hi = hi_y;

    for (unsigned dy = 0; dy < dh; dy++) {
        const float fy = (float)sy + ((float)dy + 0.5f) * (float)sh / (float)dh - 0.5f;
        const int y0 = std::max(0, std::min(h - 1, (int)std::floor(fy)));
        const int y1 = std::min(h - 1, y0 + 1);
        const float wy = std::max(0.0f, std::min(1.0f, fy - (float)y0));
        for (unsigned dx = 0; dx < dw; dx++) {
            const float fx = (float)sx + ((float)dx + 0.5f) * (float)sw / (float)dw - 0.5f;
            const int x0 = std::max(0, std::min(w - 1, (int)std::floor(fx)));
            const int x1 = std::min(w - 1, x0 + 1);
            const float wx = std::max(0.0f, std::min(1.0f, fx - (float)x0));

            const float l00 = (float)lane_detail::sample_y(yuv, w, x0, y0);
            const float l10 = (float)lane_detail::sample_y(yuv, w, x1, y0);
            const float l01 = (float)lane_detail::sample_y(yuv, w, x0, y1);
            const float l11 = (float)lane_detail::sample_y(yuv, w, x1, y1);
            const float luma = (l00 * (1.0f - wx) + l10 * wx) * (1.0f - wy) +
                               (l01 * (1.0f - wx) + l11 * wx) * wy;

            size_t idx = ((size_t)(oy + dy) * (size_t)cw + (size_t)(ox + dx)) * 4;
            uint8_t br = 0, bg_c = 0, bb = 0, ba = 0;
            if (dark_plate) {
                br = 12; bg_c = 16; bb = 24; ba = 224;
            }
            if (luma > (float)cut_lo) {
                const float t = std::max(0.0f, std::min(1.0f, (luma - (float)cut_lo) / (float)std::max(60, cut_hi - cut_lo)));
                const bool bright = t >= 0.68f;
                const uint8_t sr = bright ? hi_r : 172;
                const uint8_t sg = bright ? hi_g : 182;
                const uint8_t sb = bright ? hi_b : 196;
                const float sa = bright ? std::min(1.0f, 0.72f + (t - 0.68f) / 0.32f * 0.28f)
                                        : std::max(0.0f, (t / 0.68f) * 0.48f);
                if (dark_plate) {
                    const float inv = 1.0f - sa;
                    (*rgba)[idx + 0] = (uint8_t)std::lround(sr * sa + br * inv);
                    (*rgba)[idx + 1] = (uint8_t)std::lround(sg * sa + bg_c * inv);
                    (*rgba)[idx + 2] = (uint8_t)std::lround(sb * sa + bb * inv);
                    (*rgba)[idx + 3] = std::max<uint8_t>(ba, (uint8_t)std::lround(sa * 255.0f));
                } else {
                    (*rgba)[idx + 0] = sr;
                    (*rgba)[idx + 1] = sg;
                    (*rgba)[idx + 2] = sb;
                    (*rgba)[idx + 3] = (uint8_t)std::lround(sa * 255.0f);
                }
            } else if (dark_plate) {
                (*rgba)[idx + 0] = br;
                (*rgba)[idx + 1] = bg_c;
                (*rgba)[idx + 2] = bb;
                (*rgba)[idx + 3] = ba;
            }
        }
    }
    if (out_w) *out_w = cw;
    if (out_h) *out_h = ch;
    return true;
}

}  // namespace woc

#endif
