// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef WOC_HUD_FILTER_H
#define WOC_HUD_FILTER_H

#include <stdint.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace woc {

struct HudFilter {
    int enabled = 2;   /* 0: off, 1: auto day/night, 2: custom */
    int fade = 100;    /* 0..100: background suppression strength */
    int cut = 165;     /* 120..245: bright-line threshold */
    int detail = 100;  /* 0..100: ridge/zebra/marking boost */
    int green = 100;   /* 0..100: vivid green route retention */
    int warm = 80;     /* 0..100: red/orange/yellow traffic & signals retention */
    int gain = 100;    /* 70..140: HUD luma gain (%) */
    int top = 16;      /* 0..120: top edge smooth translucent feather (px) */
    int bottom = 16;   /* 0..120: bottom edge smooth translucent feather (px) */
    int left = 24;     /* 0..120: left edge smooth translucent feather (px) */
    int right = 24;    /* 0..120: right edge smooth translucent feather (px) */

    bool operator==(const HudFilter &o) const
    {
        return enabled == o.enabled && fade == o.fade && cut == o.cut && detail == o.detail &&
               green == o.green && warm == o.warm && gain == o.gain &&
               top == o.top && bottom == o.bottom && left == o.left && right == o.right;
    }
    bool operator!=(const HudFilter &o) const { return !(*this == o); }
};

inline int hud_limit(int x, int hi = 255) { return x < 0 ? 0 : (x > hi ? hi : x); }

/* Exact rounded division by 255 for 0 <= x <= 65025 without 32-bit idiv. */
inline int hud_div255(int x)
{
    const int t = x + 128;
    return (t + (t >> 8)) >> 8;
}

/* Precomputed smoothstep LUT [0..255] -> [0..255] and 1/span reciprocals [1..64]
 * to eliminate expensive non-pipelined 32-bit idiv stalls on MGU Atom CPUs. */
inline const uint8_t *hud_smooth_lut()
{
    static const struct Table {
        uint8_t v[256];
        Table()
        {
            for (int t = 0; t < 256; t++)
                v[t] = (uint8_t)((t * t * (765 - (t << 1)) + 32512) / (255 * 255));
        }
    } tbl;
    return tbl.v;
}

inline const uint16_t *hud_inv_span()
{
    static const struct Table {
        uint16_t v[65];
        Table()
        {
            v[0] = 0;
            for (int s = 1; s <= 64; s++)
                v[s] = (uint16_t)((255 * 256 + s / 2) / s);
        }
    } tbl;
    return tbl.v;
}

/* Smoothstep translucent optical feather (0 at edge -> 255 at/past span). */
inline int hud_smooth_fade(int dist, int span)
{
    if (span <= 0 || dist >= span)
        return 255;
    if (dist <= 0)
        return 0;
    const int t = dist * 255 / span;
    return hud_smooth_lut()[t > 255 ? 255 : t];
}

/* Smooth integer ramp: 0 at/below lo, 255 at/above hi. */
inline int hud_ramp(int v, int lo, int hi)
{
    if (v <= lo)
        return 0;
    if (v >= hi)
        return 255;
    const int span = hi - lo;
    if (span <= 64) {
        const int t = ((v - lo) * (int)hud_inv_span()[span]) >> 8;
        return t > 255 ? 255 : t;
    }
    return (v - lo) * 255 / span;
}

/* Smoothstep integer ramp: S-curve 0..255 eliminating slope corners on diagonal edges. */
inline int hud_smooth_ramp(int v, int lo, int hi)
{
    if (v <= lo)
        return 0;
    if (v >= hi)
        return 255;
    const int span = hi - lo;
    const int t = (span <= 64) ? (((v - lo) * (int)hud_inv_span()[span]) >> 8) : ((v - lo) * 255 / span);
    return hud_smooth_lut()[t > 255 ? 255 : t];
}

/* Day/night HUD map background removal on an in-place 4:2:0 atlas (Y w x h,
 * then U and V side by side at w/2 x h/2). cluster-render decodes YUV in full
 * range [0..255], so true HUD-transparent black is Y=0, U=128, V=128.
 *
 * v3 quality upgrades (designed for supersampled full-res keying BEFORE downscale):
 *  - Full-resolution keying (e.g. 828x480 -> SSE2 area downscale -> ~350x160)
 *    delivers ~2.6x supersampled anti-aliasing (SSAA) across Y, U and V,
 *    eliminating diagonal stairsteps ("毛刺") and thin-line dropout on lane-level
 *    3D navigation (AMap / Baidu / Apple Maps).
 *  - Dual-background 3D road awareness: detects dark slate 3D asphalt roads
 *    even inside daytime frames (where global bg is bright ~225..240), extracting
 *    full-width anti-aliased white lane markings, dashed dividers, zebra stripes,
 *    overhead gantries and floating white badges with continuous S-curve alpha
 *    while still rejecting bright daytime buildings, sky, parks and shadows.
 *  - Wide smooth ramps & zero-cliff removal: preserves soft anti-aliased line
 *    shoulders (alpha 8..44) instead of chopping them to binary stairs.
 *  - Compact traffic-light & countdown badge protection (40 <-, 下轮 <- 19, 665m)
 *    with optical luma + chroma saturation lift so lamps & digits stay vivid.
 *
 * When apply_edges is false (Stage 1 before supersampled downscale), edge
 * feathering is deferred to hud_filter_post_hud() on the final HUD output size
 * so top/bottom/left/right feather widths remain exact in HUD pixels. */
inline bool hud_filter_frame(uint8_t *d, int w, int h, const HudFilter &f, std::vector<uint8_t> &scratch,
                             int *io_bg = nullptr, bool *io_day = nullptr, bool apply_edges = true)
{
    if (!f.enabled || !d || w < 8 || h < 8 || ((w | h) & 1) || w > 4096 || h > 2160)
        return false;
    const int n = w * h;
    /* Layout in scratch (reused across frames, zero per-frame heap alloc):
     * [0..n)      mask_buf
     * [n..2n)     mask_tmp (for despeckle / 3x3 AA)
     * [2n..3n)    sig_buf  (confirmed compact traffic-light / badge signal strength)
     * [3n..6n)    rgb_buf  (precomputed RGB) */
    scratch.resize((size_t)n * 6);
    uint8_t *const mask_buf = scratch.data();
    uint8_t *const mask_tmp = scratch.data() + n;
    uint8_t *const sig_buf = scratch.data() + (size_t)n * 2;
    uint8_t *const rgb_buf = scratch.data() + (size_t)n * 3;
    std::memset(sig_buf, 0, (size_t)n);

    /* Resolution scale factor: 2 for full-res CarPlay (>=720 px wide), 1 for 1.5x SSAA (~636 px) or HUD-res (~424 px). */
    const int sr = w >= 720 ? 2 : 1;

    int hist[32] = {};
    int htotal = 0;
    const int hstep = sr * 4;
    for (int y = 0; y < h; y += hstep)
        for (int x = 0; x < w; x += hstep) {
            ++hist[d[y * w + x] >> 3];
            ++htotal;
        }
    const int raw_bg = 4 + 8 * int(std::max_element(hist, hist + 32) - hist);
    /* Also track P75 background luminance for dual-tone maps (e.g. Baidu Night's dark land + lighter gray road deck). */
    int raw_bg75 = raw_bg;
    {
        int acc = 0;
        const int target75 = (htotal * 3) >> 2;
        for (int b = 0; b < 32; b++) {
            acc += hist[b];
            if (acc >= target75) {
                raw_bg75 = 4 + 8 * b;
                break;
            }
        }
    }
    int bg = raw_bg;
    bool day;
    if (io_bg && *io_bg >= 0) {
        bg = *io_bg + (raw_bg - *io_bg) / 4;
        *io_bg = bg;
        if (io_day) {
            if (*io_day && bg <= 145)
                *io_day = false;
            else if (!*io_day && bg >= 162)
                *io_day = true;
            day = *io_day;
        } else {
            day = bg >= 155;
        }
    } else {
        day = bg >= 155;
        if (io_bg)
            *io_bg = bg;
        if (io_day)
            *io_day = day;
    }

    /* Single linear YUV->RGB pass (chroma shared per 2x2 block). */
    const int half_w = w >> 1;
    const uint8_t *const u_plane = d + n;
    for (int y = 0; y < h; y += 2) {
        const uint8_t *const y0 = d + y * w;
        const uint8_t *const y1 = y0 + w;
        const uint8_t *const ur = u_plane + (y >> 1) * w;
        const uint8_t *const vr = ur + half_w;
        uint8_t *o0 = rgb_buf + (size_t)y * w * 3;
        uint8_t *o1 = o0 + (size_t)w * 3;
        for (int cx = 0; cx < half_w; cx++) {
            const int u = int(ur[cx]) - 128;
            const int v = int(vr[cx]) - 128;
            const int dr = (359 * v) >> 8;
            const int dg = -((88 * u + 183 * v) >> 8);
            const int db = (454 * u) >> 8;
            const int x = cx << 1;
            const int l00 = y0[x], l01 = y0[x + 1], l10 = y1[x], l11 = y1[x + 1];
            o0[0] = (uint8_t)hud_limit(l00 + dr); o0[1] = (uint8_t)hud_limit(l00 + dg); o0[2] = (uint8_t)hud_limit(l00 + db);
            o0[3] = (uint8_t)hud_limit(l01 + dr); o0[4] = (uint8_t)hud_limit(l01 + dg); o0[5] = (uint8_t)hud_limit(l01 + db);
            o1[0] = (uint8_t)hud_limit(l10 + dr); o1[1] = (uint8_t)hud_limit(l10 + dg); o1[2] = (uint8_t)hud_limit(l10 + db);
            o1[3] = (uint8_t)hud_limit(l11 + dr); o1[4] = (uint8_t)hud_limit(l11 + dg); o1[5] = (uint8_t)hud_limit(l11 + db);
            o0 += 6;
            o1 += 6;
        }
    }

    /* Smooth continuous white/bright-line thresholds anchored to measured bg & bg75
     * (fixes the old f.cut < 210 cliff where daytime Baidu/Amap backgrounds leaked when cut=160!). */
    const int cut_delta = (f.cut - 180) / 4;
    const int night_floor = std::max(bg + 28, std::min(raw_bg75 + 24, 152));
    const int night_cut = std::max(night_floor, std::max(72, f.cut - 22));
    const int day_anchor = std::max(bg + 10, raw_bg75 + 6);
    const int day_cut = hud_limit(std::max(bg + 6, day_anchor + cut_delta), 250);
    const int span = sr == 2 ? std::max(28, std::min(46, w / 22))
                             : (w < 320 ? std::max(10, std::min(22, w / 10)) : std::max(14, std::min(26, w / 22)));
    const int dspan = std::max(7, span * 7 / 10);
    /* Short-range contrast span for compact traffic-light lamps & floating badges. */
    const int sig_span = sr == 2 ? 18 : (w >= 520 ? 12 : (w < 320 ? 7 : 9));
    const int sig_dspan = sr == 2 ? 13 : (w >= 520 ? 9 : (w < 320 ? 5 : 7));
    /* Local 3D-road bilateral contrast spans (wider than a lane line, narrower than a lane). */
    const int r1 = 2 * sr;
    const int r2 = 4 * sr;
    const int road_sp1 = 5 * sr;
    const int road_sp2 = 9 * sr;

    auto span_peak = [&](int x, int y, int sc, int sp, int dsp, auto sig_at) -> int {
        auto pair_min = [&](int x1, int y1, int x2, int y2) {
            const int a = sc - sig_at(x1, y1), b = sc - sig_at(x2, y2);
            return (a > 0 && b > 0) ? (a < b ? a : b) : 0;
        };
        const int lx = std::max(0, x - sp), rx = std::min(w - 1, x + sp);
        const int uy = std::max(0, y - sp), dy = std::min(h - 1, y + sp);
        int best = std::max(pair_min(lx, y, rx, y), pair_min(x, uy, x, dy));
        const int dlx = std::max(0, x - dsp), drx = std::min(w - 1, x + dsp);
        const int duy = std::max(0, y - dsp), ddy = std::min(h - 1, y + dsp);
        best = std::max(best, pair_min(dlx, duy, drx, ddy));
        best = std::max(best, pair_min(dlx, ddy, drx, duy));
        return best;
    };
    const auto sig_blue = [&](int xx, int yy) {
        const uint8_t *p = rgb_buf + (size_t)(yy * w + xx) * 3;
        return int(p[2]) - int(p[0]);
    };
    const auto sig_green = [&](int xx, int yy) {
        const uint8_t *p = rgb_buf + (size_t)(yy * w + xx) * 3;
        return int(p[1]) - int(p[0]);
    };
    const auto sig_warm = [&](int xx, int yy) {
        const uint8_t *p = rgb_buf + (size_t)(yy * w + xx) * 3;
        return int(p[0]) - int(p[2]);
    };
    const auto sig_red = [&](int xx, int yy) {
        const uint8_t *p = rgb_buf + (size_t)(yy * w + xx) * 3;
        return int(p[0]) - std::max(int(p[1]), int(p[2]));
    };
    const auto sig_yel = [&](int xx, int yy) {
        const uint8_t *p = rgb_buf + (size_t)(yy * w + xx) * 3;
        return std::min(int(p[0]), int(p[1])) - int(p[2]);
    };
    const auto sig_luma = [&](int xx, int yy) { return int(d[yy * w + xx]); };

    const bool do_ribbon = (w >= 64 && h >= 32);
    const int cut_shift = (f.cut - 180) / 3; /* balanced continuous sensitivity around cut=180 */
    const int fade256 = (f.fade * 256 + 50) / 100;
    const int detail256 = (f.detail * 256 + 50) / 100;
    const int green256 = (f.green * 256 + 50) / 100;
    const int warm256 = (f.warm * 256 + 50) / 100;
    uint8_t edge_x[4096];
    if (apply_edges) {
        for (int x = 0; x < w; x++) {
            const int lf = hud_smooth_fade(x, f.left);
            const int rf = hud_smooth_fade(w - 1 - x, f.right);
            edge_x[x] = (uint8_t)hud_div255(lf * rf);
        }
    }
    int kept = 0;
    int sig_count = 0;

    for (int y = 0; y < h; y++) {
        const int top_f = apply_edges ? hud_smooth_fade(y, f.top) : 255;
        const int bot_f = apply_edges ? hud_smooth_fade(h - 1 - y, f.bottom) : 255;
        const int vert_f = hud_div255(top_f * bot_f);
        const int row_i = y * w;
        const uint8_t *rgb_p = rgb_buf + (size_t)row_i * 3;

        /* Preclamp vertical offsets for local 3D-road bilateral probe. */
        const int yu1 = std::max(0, y - road_sp1), yd1 = std::min(h - 1, y + road_sp1);
        const int yu2 = std::max(0, y - road_sp2), yd2 = std::min(h - 1, y + road_sp2);
        const int du1_row = yu1 * w, dd1_row = yd1 * w;
        const int du2_row = yu2 * w, dd2_row = yd2 * w;

        for (int x = 0; x < w; x++, rgb_p += 3) {
            const int i = row_i + x;
            const int l = d[i];
            const int r = rgb_p[0], g = rgb_p[1], b = rgb_p[2];
            const int hi = std::max(r, std::max(g, b)), lo = std::min(r, std::min(g, b)), sat = hi - lo;

            /* Fast-path dark neutral night-map background (skips ~70% of night pixels in 2 checks). */
            if (!day && sat < 36 && l < night_cut - 20) {
                const int mask = 255 - ((255 * fade256) >> 8);
                mask_buf[i] = apply_edges ? (uint8_t)hud_div255(mask * hud_div255(vert_f * edge_x[x])) : (uint8_t)mask;
                if (mask_buf[i] > 95)
                    ++kept;
                continue;
            }
            /* Fast-path flat bright daytime background (skips ~65% of daytime sky/land pixels for fast full-res SSAA). */
            if (day && sat < 32 && l < day_cut - 8 && l > 148 &&
                x >= road_sp1 && x < w - road_sp1 && y >= road_sp1 && y < h - road_sp1) {
                const int nl = d[i - road_sp1], nr = d[i + road_sp1];
                const int nu = d[du1_row + x], nd = d[dd1_row + x];
                if (nl > 148 && nr > 148 && nu > 148 && nd > 148 &&
                    std::abs(l - nl) < 12 && std::abs(l - nr) < 12 &&
                    std::abs(l - nu) < 12 && std::abs(l - nd) < 12) {
                    const int mask = 255 - ((255 * fade256) >> 8);
                    mask_buf[i] = apply_edges ? (uint8_t)hud_div255(mask * hud_div255(vert_f * edge_x[x])) : (uint8_t)mask;
                    if (mask_buf[i] > 95)
                        ++kept;
                    continue;
                }
            }

            /* 1. White / bright road markings, zebra crossings, gantries & floating white pills. */
            int keep_white = 0;
            int ridge = 0;
            if (sat < 96 && (l >= 96 || !day)) {
                const bool need_ridge = (!day && l >= bg + 36) || (day && f.detail > 0 && l >= std::max(160, f.cut - 62));
                if (need_ridge && x >= r1 && y >= r1 && x < w - r1 && y < h - r1) {
                    const int rw1 = r1 * w;
                    const int l_l1 = d[i - r1], l_r1 = d[i + r1], l_u1 = d[i - rw1], l_d1 = d[i + rw1];
                    if (l > l_l1 || l > l_r1 || l > l_u1 || l > l_d1) {
                        auto bi = [&](int a, int b2) {
                            const int da = l - a, db = l - b2;
                            return (da > 0 && db > 0) ? (da < db ? da : db) : 0;
                        };
                        ridge = std::max(bi(l_l1, l_r1), bi(l_u1, l_d1));
                        ridge = std::max(ridge, bi(d[i - rw1 - r1], d[i + rw1 + r1]));
                        ridge = std::max(ridge, bi(d[i - rw1 + r1], d[i + rw1 - r1]));
                        if (x >= r2 && y >= r2 && x < w - r2 && y < h - r2) {
                            const int rw2 = r2 * w;
                            ridge = std::max(ridge, bi(d[i - r2], d[i + r2]));
                            ridge = std::max(ridge, bi(d[i - rw2], d[i + rw2]));
                            ridge = std::max(ridge, bi(d[i - rw2 - r2], d[i + rw2 + r2]));
                            ridge = std::max(ridge, bi(d[i - rw2 + r2], d[i + rw2 - r2]));
                        }
                    }
                }
                const int blue_tint = (!day && b > r + 26) ? (b - r - 26) : 0;
                const int eff_sat = sat + blue_tint;
                const int neutral = hud_smooth_ramp(96 - eff_sat, 0, 38);
                if (!day) {
                    const int detail_boost = (l >= bg + 36) ? ((ridge * detail256) >> 8) : 0;
                    const int line = hud_smooth_ramp(l + detail_boost, night_cut - 18, night_cut + 26);
                    keep_white = (line * neutral) >> 8;
                } else {
                    int line = 0;
                    /* 1a. Global bright white markings on bright daytime 2D maps (smooth 24-level S-ramp). */
                    if (sat < 58 && l > day_cut - 6) {
                        const int day_neutral = hud_smooth_ramp(58 - sat, 0, 26);
                        line = (hud_smooth_ramp(l, day_cut - 6, std::min(255, day_cut + 18)) * day_neutral) >> 8;
                    }
                    /* 1b. Dual-background 3D lane-level dark asphalt road detection:
                     *     Fast cardinal dark-asphalt guard skips bright sky/buildings in 1 check. */
                    if (l >= std::max(96, 118 + cut_shift) && line < 255) {
                        const int xl1 = std::max(0, x - road_sp1), xr1 = std::min(w - 1, x + road_sp1);
                        const int p_l1 = d[row_i + xl1], p_r1 = d[row_i + xr1];
                        const int p_u1 = d[du1_row + x], p_d1 = d[dd1_row + x];
                        if (p_l1 <= 148 || p_r1 <= 148 || p_u1 <= 148 || p_d1 <= 148) {
                            const int xl2 = std::max(0, x - road_sp2), xr2 = std::min(w - 1, x + road_sp2);
                            auto eval_pair = [&](int a, int b2, int &best_contrast, int &dark_surr) {
                                const int da = l - a, db = l - b2;
                                if (da > 0 && db > 0) {
                                    const int c = da < db ? da : db;
                                    const int mx = a > b2 ? a : b2;
                                    if (mx < dark_surr) dark_surr = mx;
                                    if (c > best_contrast && mx <= 148) best_contrast = c;
                                }
                            };
                            int road_c = 0, dark_surr = 255;
                            eval_pair(p_l1, p_r1, road_c, dark_surr);
                            eval_pair(p_u1, p_d1, road_c, dark_surr);
                            eval_pair(d[du1_row + xl1], d[dd1_row + xr1], road_c, dark_surr);
                            eval_pair(d[du1_row + xr1], d[dd1_row + xl1], road_c, dark_surr);
                            eval_pair(d[row_i + xl2], d[row_i + xr2], road_c, dark_surr);
                            eval_pair(d[du2_row + x], d[dd2_row + x], road_c, dark_surr);
                            if (road_c >= 16 && dark_surr <= 142) {
                                const int dark_conf = hud_smooth_ramp(142 - dark_surr, 0, 26);
                                const int lo_c = std::max(14, 18 + cut_shift / 2);
                                const int hi_c = lo_c + 44;
                                const int rc_keep = (hud_smooth_ramp(road_c, lo_c, hi_c) * dark_conf) >> 8;
                                line = std::max(line, rc_keep);
                            }
                        }
                    }
                    /* 1c. Fine ridge boost for thin markings & zebra stripes on lighter roads
                     *     (threshold 14 rejects 1px H.264 mosquito-ringing burrs along road edges). */
                    const int base_l = l - ridge;
                    if (f.detail > 0 && ridge >= 14 && l >= std::max(168, f.cut - 38) &&
                        (l >= bg + 6 || base_l < bg - 32)) {
                        const int r_keep = (hud_smooth_ramp(ridge, 14, 36) * detail256) >> 8;
                        line = std::max(line, r_keep);
                    }
                    /* 1d. 3D horizon/top-sky flat-haze damper (suppresses Baidu/Amap daytime sky mist). */
                    if (line > 0 && y < (h * 22) / 100 && ridge < 14) {
                        const int sky_damp = hud_smooth_ramp(y, 0, std::max(4, (h * 22) / 100));
                        line = hud_div255(line * (96 + ((sky_damp * 159) >> 8)));
                    }
                    keep_white = (line * neutral) >> 8;
                }
            }

            /* 2. Vivid green / cyan-green navigation route (strict purity rejects Baidu daytime mint parks
             *    AND Baidu V22 nighttime 3D glowing green trees g~151 while keeping emerald/cyan routes 100% vivid). */
            int keep_green = 0;
            const int g_diff = g - r;
            const int g_min_diff = day ? 32 : 24;
            const int g_min_sat  = day ? 56 : 48;
            const int g_min_luma = day ? 82 : 158;
            if (f.green > 0 && g_diff > g_min_diff && g >= g_min_luma && sat > g_min_sat && g - b > -26) {
                const int purity = g_diff * 255 / g;
                const int rg_s = std::min(hud_smooth_ramp(g_diff, g_min_diff, g_min_diff + 42),
                                          hud_smooth_ramp(sat, g_min_sat, g_min_sat + 42));
                const int pg_s = std::min(hud_smooth_ramp(purity, day ? 100 : 72, day ? 150 : 120),
                                          hud_smooth_ramp(g, g_min_luma, g_min_luma + 40));
                const int gb_s = hud_smooth_ramp(g - b, -26, 10);
                const int pastel_ok = day ? hud_smooth_ramp(175 - r, 0, 50) : 255;
                keep_green = (hud_div255(hud_div255(std::min(rg_s, pg_s) * gb_s) * pastel_ok) * green256) >> 8;
            }

            /* 3. Red / orange / amber traffic bars & signals (rejects Baidu daytime cream/yellow arterial roads). */
            int keep_warm = 0;
            const int w_diff = r - b;
            const int w_min_diff = day ? 52 : 28;
            const int w_min_sat  = day ? 64 : 46;
            if (f.warm > 0 && w_diff > w_min_diff && r >= 92 && sat > w_min_sat && r - g > -28) {
                const int purity = w_diff * 255 / r;
                const int rw_s = std::min(hud_smooth_ramp(w_diff, w_min_diff, w_min_diff + 48),
                                          hud_smooth_ramp(sat, w_min_sat, w_min_sat + 46));
                const int pw_s = std::min(hud_smooth_ramp(purity, day ? 118 : 78, day ? 168 : 126),
                                          hud_smooth_ramp(r, 92, 136));
                const int rg_s = hud_smooth_ramp(r - g, -28, 6);
                const int cream_ok = day ? hud_smooth_ramp(148 - b, 0, 48) : 255;
                keep_warm = (hud_div255(hud_div255(std::min(rw_s, pw_s) * rg_s) * cream_ok) * warm256) >> 8;
            }

            /* 4. Blue ego arrow / guidance indicator:
             *    - Day: rejects pale-blue rivers & 3D sky (high r, low purity).
             *    - Night: rejects Baidu V22 deep-indigo night sky & 3D skyscraper walls/windows
             *      (RGB ~ 66,112,196 where g < 145 & b < 210), keeping only bright luminous cyan-blue
             *      ego rings & navigation turn arrows (b >= 205, g >= 148). */
            int keep_blue = 0;
            const int b_diff = b - r;
            const int b_min_diff = day ? 62 : 90;
            const int b_min_sat  = day ? 78 : 96;
            const int b_min_val  = day ? 132 : 206;
            if (b_diff > b_min_diff && b >= b_min_val && sat > b_min_sat && b - g > -6 && (day || g >= 146)) {
                const int purity = b_diff * 255 / b;
                const int rb_s = std::min(hud_smooth_ramp(b_diff, b_min_diff, b_min_diff + 48),
                                          hud_smooth_ramp(sat, b_min_sat, b_min_sat + 44));
                const int pb_s = std::min(hud_smooth_ramp(purity, day ? 128 : 112, day ? 174 : 156),
                                          hud_smooth_ramp(b, b_min_val, std::min(255, b_min_val + 38)));
                const int bg_s = hud_smooth_ramp(b - g, -6, 22);
                const int sky_ok = day ? hud_smooth_ramp(155 - r, 0, 45)
                                       : (y < (h * 45) / 100 ? hud_smooth_ramp(g - 146, 0, 36) : 255);
                keep_blue = hud_div255(hud_div255(std::min(rb_s, pb_s) * bg_s) * sky_ok);
            }

            /* 5. Compact traffic-light & speed/emergency badge detector (vivid red/amber/emerald lamps). */
            int keep_signal = 0;
            if (do_ribbon && sat >= 36) {
                const int r_diff = r - std::max(g, b);
                if (f.warm > 0 && r_diff > 20 && r >= 76) {
                    const int cand = (std::min(hud_smooth_ramp(r_diff, 20, 56), hud_smooth_ramp(r, 76, 126)) * warm256) >> 8;
                    if (cand > 12) {
                        const int cpeak = span_peak(x, y, r_diff, sig_span, sig_dspan, sig_red);
                        if (cpeak >= 12)
                            keep_signal = std::max(keep_signal, hud_div255(cand * hud_smooth_ramp(cpeak, 10, 30)));
                    }
                }
                const int y_diff = std::min(r, g) - b;
                const int y_min_diff = day ? 72 : 46;
                if (f.warm > 0 && y_diff > y_min_diff && (!day || b < 130) && r >= 136 && g >= 100 && std::abs(r - g) <= 76) {
                    const int cand = (std::min(hud_smooth_ramp(y_diff, y_min_diff, y_min_diff + 52), hud_smooth_ramp(r, 136, 184)) * warm256) >> 8;
                    if (cand > 12) {
                        const int cpeak = span_peak(x, y, y_diff, sig_span, sig_dspan, sig_yel);
                        if (cpeak >= 18)
                            keep_signal = std::max(keep_signal, hud_div255(cand * hud_smooth_ramp(cpeak, 16, 38)));
                    }
                }
                if (f.green > 0 && g_diff > 26 && g >= 88 && (g - b) >= -36 && sat >= 42) {
                    const int cand = (std::min(hud_smooth_ramp(g_diff, 26, 66), hud_smooth_ramp(g, 88, 134)) * green256) >> 8;
                    if (cand > 12) {
                        const int cpeak = span_peak(x, y, g_diff, sig_span, sig_dspan, sig_green);
                        if (cpeak >= 16)
                            keep_signal = std::max(keep_signal, hud_div255(cand * hud_smooth_ramp(cpeak, 14, 36)));
                    }
                }
            }
            if (keep_signal > 0) {
                sig_buf[i] = (uint8_t)hud_limit(keep_signal);
                if (keep_signal >= 48)
                    ++sig_count;
            }

            /* Wide-span ribbon rejection (kills large parks, rivers, roofs) while
             * never suppressing confirmed compact signals or dark-road markings. */
            if (do_ribbon) {
                if (keep_blue > 0) {
                    const int peak = span_peak(x, y, b_diff, span, dspan, sig_blue);
                    if (peak < 26)
                        keep_blue = hud_div255(keep_blue * hud_smooth_ramp(peak, 6, 26));
                }
                if (keep_green > 0 && keep_signal < keep_green) {
                    const int peak = span_peak(x, y, g_diff, span, dspan, sig_green);
                    if (peak < 22)
                        keep_green = hud_div255(keep_green * hud_smooth_ramp(peak, 5, 22));
                }
                if (keep_warm > 0 && keep_signal < keep_warm) {
                    const int peak = span_peak(x, y, w_diff, span, dspan, sig_warm);
                    if (peak < 22)
                        keep_warm = hud_div255(keep_warm * hud_smooth_ramp(peak, 5, 22));
                }
                if (keep_white > 0 && ridge < 12 && f.fade >= 50) {
                    const int peak = span_peak(x, y, l, span, dspan, sig_luma);
                    const int p_lo = day ? 12 : 6;
                    const int p_hi = day ? 30 : 18;
                    if (peak < p_hi)
                        keep_white = hud_div255(keep_white * hud_smooth_ramp(peak + ridge, p_lo, p_hi));
                }
            }

            const int keep = std::max(std::max(keep_white, keep_green),
                                      std::max(std::max(keep_warm, keep_blue), keep_signal));
            const int mask = 255 - (((255 - keep) * fade256) >> 8);
            if (apply_edges) {
                const int edge_f = hud_div255(vert_f * edge_x[x]);
                mask_buf[i] = (uint8_t)hud_div255(mask * edge_f);
            } else {
                mask_buf[i] = (uint8_t)mask;
            }
            if (mask_buf[i] > 95)
                ++kept;
        }
    }
    if (kept < std::max(8, n / 2000))
        return false;

    /* Two-zone traffic-light badge & countdown-digit guard:
     *  - Zone 1 (immediate ±3*sr): protects bright white ring / turn arrow right on the lamp.
     *  - Zone 2 (horizontal capsule dx∈[-8*sr,+18*sr], dy∈[-4*sr,+4*sr]): protects countdown
     *    digits ("28", "19", "下轮 15") inside the dark traffic-light capsule even when cut=210,
     *    strictly gated on adjacent dark capsule housing (<=122) so daytime bg never leaks! */
    const int gr = 3 * sr;
    const int pill_l = (w >= 520 && sr == 1) ? 12 : (8 * sr);
    const int pill_r = (w >= 520 && sr == 1) ? 24 : (18 * sr);
    const int pill_y = (w >= 520 && sr == 1) ? 6 : (4 * sr);
    const int dark_chk = (w >= 520 && sr == 1) ? 4 : (3 * sr);
    if (sig_count > 0 && sig_count < n / 12) {
        const int digit_l_lo = day ? std::min(228, std::max(142, bg - 34)) : std::min(186, bg + 24);
        const int digit_l_hi = std::min(254, digit_l_lo + 32);
        /* Step by sr when scanning signal anchors to keep CPU cost tiny while covering every lamp */
        for (int y = pill_y; y < h - pill_y; y += sr) {
            const int row = y * w;
            for (int x = pill_l; x < w - pill_r; x += sr) {
                const int s = sig_buf[row + x];
                if (s < 56)
                    continue;
                for (int dy = -pill_y; dy <= pill_y; dy++) {
                    const int ny = y + dy;
                    const int nr = ny * w;
                    for (int dx = -pill_l; dx <= pill_r; dx++) {
                        if (dx == 0 && dy == 0)
                            continue;
                        const int nx = x + dx;
                        const int ni = nr + nx;
                        if (mask_buf[ni] >= 235)
                            continue;
                        const int nl = d[ni];
                        if (nl < digit_l_lo)
                            continue;
                        const uint8_t *np = rgb_buf + (size_t)ni * 3;
                        const int nhi = std::max(np[0], std::max(np[1], np[2]));
                        const int nlo = std::min(np[0], std::min(np[1], np[2]));
                        if (nhi - nlo >= 74)
                            continue;
                        const bool near_lamp = (std::abs(dx) <= gr && std::abs(dy) <= gr);
                        if (!near_lamp) {
                            /* Require dark traffic-light capsule housing right beside the digit */
                            const int x0 = std::max(0, nx - dark_chk), x1 = std::min(w - 1, nx + dark_chk);
                            const int y0 = std::max(0, ny - dark_chk), y1 = std::min(h - 1, ny + dark_chk);
                            const int min_surr = std::min(std::min(d[nr + x0], d[nr + x1]),
                                                          std::min(d[y0 * w + nx], d[y1 * w + nx]));
                            if (min_surr > 122)
                                continue;
                        }
                        const int boost = hud_smooth_ramp(nl, digit_l_lo, digit_l_hi) * std::min(255, s + 40) / 255;
                        int ef = 255;
                        if (apply_edges) {
                            const int tf = hud_smooth_fade(ny, f.top);
                            const int bf = hud_smooth_fade(h - 1 - ny, f.bottom);
                            const int vf = (tf * bf + 127) / 255;
                            const int lf = hud_smooth_fade(nx, f.left);
                            const int rf = hud_smooth_fade(w - 1 - nx, f.right);
                            ef = (((vf * lf + 127) / 255) * rf + 127) / 255;
                        }
                        const int bm = (255 - (255 - boost) * f.fade / 100) * ef / 255;
                        if (bm > mask_buf[ni])
                            mask_buf[ni] = (uint8_t)bm;
                    }
                }
            }
        }
    }

    /* Pass A: Despeckle + H.264 1px edge-burr ("毛刺") pruner.
     * Removes isolated 1 px noise speckles AND 1 px H.264 mosquito-ringing whiskers
     * jutting off road edges without touching traffic lights or solid lane cores. */
    std::memcpy(mask_tmp, mask_buf, (size_t)n);
    if (f.fade >= 50) {
        for (int y = 1; y < h - 1; y++) {
            const int r0 = (y - 1) * w, r1 = y * w, r2 = (y + 1) * w;
            for (int x = 1; x < w - 1; x++) {
                const int i = r1 + x;
                const int m = mask_buf[i];
                if (m == 0 || sig_buf[i] >= 40)
                    continue;
                const int a0 = mask_buf[r0 + x - 1], a1 = mask_buf[r0 + x], a2 = mask_buf[r0 + x + 1];
                const int b0 = mask_buf[r1 + x - 1],                        b2 = mask_buf[r1 + x + 1];
                const int c0 = mask_buf[r2 + x - 1], c1 = mask_buf[r2 + x], c2 = mask_buf[r2 + x + 1];
                const int cnt4 = (a1 > 32) + (b0 > 32) + (b2 > 32) + (c1 > 32);
                const int cnt8 = cnt4 + (a0 > 32) + (a2 > 32) + (c0 > 32) + (c2 > 32);
                if (cnt8 <= 1) {
                    mask_tmp[i] = 0;
                } else if (cnt8 == 2 && cnt4 == 0) {
                    const int nb_max = std::max(std::max(a0, a2), std::max(c0, c2));
                    if (nb_max < 180)
                        mask_tmp[i] = 0;
                } else if (cnt4 <= 1 && cnt8 <= 2 && m < 145) {
                    /* Prune 1px low-alpha ringing whisker sticking off a road border */
                    mask_tmp[i] = (m < 110) ? 0 : (uint8_t)(m >> 2);
                }
            }
        }
    }

    /* Pass B: Clean edge-preserving 3x3 Gaussian AA (no low-alpha halo bloat!).
     * Traffic-light lamps get solid core reinforcement so small distant lamps
     * stay bold and vibrant through 2x SSAA downscaling onto the HUD. */
    const int tiny_floor = f.fade >= 95 ? 10 : 0;
    for (int y = 1; y < h - 1; y++) {
        const int r0 = (y - 1) * w, r1 = y * w, r2 = (y + 1) * w;
        for (int x = 1; x < w - 1; x++) {
            const int i = r1 + x;
            const int m = mask_tmp[i];
            const int a1 = mask_tmp[r0 + x], b0 = mask_tmp[r1 + x - 1], b2 = mask_tmp[r1 + x + 1], c1 = mask_tmp[r2 + x];
            if (m == 0 && (a1 | b0 | b2 | c1) == 0) {
                mask_buf[i] = 0;
                continue;
            }
            const int sum = mask_tmp[r0 + x - 1] + (a1 << 1) + mask_tmp[r0 + x + 1] +
                            (b0 << 1)            + (m  << 2) + (b2 << 1) +
                            mask_tmp[r2 + x - 1] + (c1 << 1) + mask_tmp[r2 + x + 1];
            const int smooth = (sum + 8) >> 4;
            int out_m;
            if (sig_buf[i] >= 40) {
                out_m = std::min(255, std::max(m, smooth) + 28);
            } else if (m >= 165) {
                /* Keep line cores crisp (80% core + 20% AA) */
                out_m = (m * 4 + smooth + 2) / 5;
            } else if (m == 0) {
                /* Only smooth right alongside strong solid line edges (no noise bloat) */
                out_m = smooth >= 36 ? (smooth >> 1) : 0;
            } else {
                /* Blend smoothly for soft shoulder pixels */
                out_m = (m + smooth * 3 + 2) >> 2;
            }
            if (out_m < tiny_floor)
                out_m = 0;
            mask_buf[i] = (uint8_t)out_m;
        }
    }

    /* Premultiplied YUV 4:2:0 composition (strict Y=0, U=128, V=128 background). */
    const int gain_pct = apply_edges ? f.gain : 100; /* apply user gain in post_hud when supersampling */
    const int gain256 = (gain_pct * 256 + 50) / 100;
    for (int y = 0; y < h; y += 2) {
        const int r0 = y * w, r1 = r0 + w;
        const int cr = n + (y >> 1) * w;
        for (int x = 0; x < w; x += 2) {
            const int i = r0 + x, c = cr + (x >> 1);
            const int a0 = mask_buf[i], a1 = mask_buf[i + 1], a2 = mask_buf[r1 + x], a3 = mask_buf[r1 + x + 1];
            if ((a0 | a1 | a2 | a3) == 0) {
                d[i] = 0; d[i + 1] = 0; d[r1 + x] = 0; d[r1 + x + 1] = 0;
                d[c] = 128; d[c + half_w] = 128;
                continue;
            }
            const int idx[4] = {i, i + 1, r1 + x, r1 + x + 1};
            const int aa[4] = {a0, a1, a2, a3};
            int a_max = 0, a_sum = 0, sig_max = 0;
            for (int t = 0; t < 4; t++) {
                const int k = idx[t];
                const int a = aa[t];
                const int sg = sig_buf[k];
                if (a > a_max)
                    a_max = a;
                if (sg > sig_max)
                    sig_max = sg;
                a_sum += a;
                int level = gain_pct == 100 ? int(d[k]) : hud_limit((int(d[k]) * gain256 + 128) >> 8);
                if (sg >= 40) {
                    /* Strong optical lift for traffic-light lamps (pure red Y~93 -> vibrant Y~171 on HUD) */
                    const int lift = (sg * 78) >> 8;
                    if (level < 244)
                        level = std::min(244, level + lift);
                }
                d[k] = (uint8_t)hud_div255(level * a);
            }
            if (a_max < 10 && f.fade >= 95) {
                d[c] = 128;
                d[c + half_w] = 128;
            } else if (sig_max >= 40) {
                const int c_alpha = (a_max * 3 + (a_sum >> 2)) >> 2;
                const int sat_mul = 256 + ((sig_max * 122) >> 8);
                const int du = ((((int(d[c]) - 128) * c_alpha) >> 8) * sat_mul) >> 8;
                const int dv = ((((int(d[c + half_w]) - 128) * c_alpha) >> 8) * sat_mul) >> 8;
                d[c] = (uint8_t)hud_limit(128 + du);
                d[c + half_w] = (uint8_t)hud_limit(128 + dv);
            } else {
                const int c_alpha = ((a_sum + a_max) * 51) >> 8;
                d[c] = (uint8_t)(128 + (((int(d[c]) - 128) * c_alpha) >> 8));
                d[c + half_w] = (uint8_t)(128 + (((int(d[c + half_w]) - 128) * c_alpha) >> 8));
            }
        }
    }
    return true;
}

/* Stage 2 post-downscale HUD optical polish (runs on final HUD dw x dh atlas):
 *  - Applies exact HUD-pixel smoothstep 4-edge feathering (top/bottom/left/right)
 *  - Applies gentle windshield clarity lift + user f.gain without amplifying ringing
 *  - Snaps sub-visible residual haze (<= 6) to strict transparent black (Y=0). */
inline void hud_filter_post_hud(uint8_t *d, int w, int h, const HudFilter &f)
{
    if (!f.enabled || !d || w < 4 || h < 4 || ((w | h) & 1) || w > 4096)
        return;
    const int n = w * h;
    const int half_w = w >> 1;

    uint8_t y_lut[256];
    const int strict_zero = f.fade >= 95 ? 6 : 0;
    for (int v = 0; v < 256; v++) {
        if (v <= strict_zero) {
            y_lut[v] = 0;
        } else {
            const int lift = (v * (255 - v) * 32) >> 16;
            const int boosted = (v + lift) * f.gain / 100;
            y_lut[v] = (uint8_t)hud_limit(boosted);
        }
    }

    uint8_t hf[4096];
    for (int x = 0; x < w; x++) {
        const int lf = hud_smooth_fade(x, f.left);
        const int rf = hud_smooth_fade(w - 1 - x, f.right);
        hf[x] = (uint8_t)hud_div255(lf * rf);
    }

    for (int y = 0; y < h; y += 2) {
        const int vf0 = hud_div255(hud_smooth_fade(y, f.top) * hud_smooth_fade(h - 1 - y, f.bottom));
        const int vf1 = hud_div255(hud_smooth_fade(y + 1, f.top) * hud_smooth_fade(h - 2 - y, f.bottom));
        const int vfc = (vf0 + vf1) >> 1;
        uint8_t *const y0 = d + y * w;
        uint8_t *const y1 = y0 + w;
        uint8_t *const ur = d + n + (y >> 1) * w;
        uint8_t *const vr = ur + half_w;

        for (int cx = 0; cx < half_w; cx++) {
            const int x = cx << 1;
            const int hf0 = hf[x];
            const int hf1 = hf[x + 1];
            const int ef00 = hud_div255(vf0 * hf0);
            const int ef01 = hud_div255(vf0 * hf1);
            const int ef10 = hud_div255(vf1 * hf0);
            const int ef11 = hud_div255(vf1 * hf1);

            const int p00 = hud_div255(int(y_lut[y0[x]])     * ef00);
            const int p01 = hud_div255(int(y_lut[y0[x + 1]]) * ef01);
            const int p10 = hud_div255(int(y_lut[y1[x]])     * ef10);
            const int p11 = hud_div255(int(y_lut[y1[x + 1]]) * ef11);
            y0[x]     = (uint8_t)p00;
            y0[x + 1] = (uint8_t)p01;
            y1[x]     = (uint8_t)p10;
            y1[x + 1] = (uint8_t)p11;

            const int pmax = std::max(std::max(p00, p01), std::max(p10, p11));
            if (pmax <= strict_zero) {
                ur[cx] = 128;
                vr[cx] = 128;
            } else {
                const int efc = hud_div255(vfc * ((hf0 + hf1) >> 1));
                if (efc < 255) {
                    ur[cx] = (uint8_t)(128 + (((int(ur[cx]) - 128) * efc) >> 8));
                    vr[cx] = (uint8_t)(128 + (((int(vr[cx]) - 128) * efc) >> 8));
                }
            }
        }
    }
}

}  // namespace woc

#endif
