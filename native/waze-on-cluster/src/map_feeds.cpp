// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Robert Nisipeanu
#include "map_feeds.h"

#include <algorithm>
#include <cstdio>

#include "log.h"

namespace woc {

MapFeeds::MapFeeds(const FeedConfig &base, bool cluster, bool hud, unsigned hud_fps)
    : base_(base), hud_fps_(hud_fps), cluster_on_(cluster), hud_on_(hud), frame_w_(base.video.w),
      frame_h_(base.video.h)
{
    base_.target = "map";
    follow();
}

bool MapFeeds::hud_nav_active(int64_t now_ms) const
{
    return hud_preview_ || nav_guiding_ || maneuver_.kind != Maneuver::None || live_lane_active_ ||
           (nav_hold_until_ms_ > 0 && now_ms < nav_hold_until_ms_);
}

void MapFeeds::follow()
{
    /* A feed made while the other is there starts from its newest picture:
     * the HUD's is made first, so it can still take the cluster's. */
    const bool cluster_on = cluster_on_ && !bmw_route_;
    const bool hud_on = hud_on_ && !bmw_route_ && (!base_.hud_nav_only || hud_nav_active(last_poll_ms_));
    if (hud_on && !hud_) {
        FeedConfig fc = base_;
        fc.target = "hud";
        fc.rect = MapRect();   /* map_rect is the cluster's */
        fc.video.fps = hud_fps_;
        /* pan_blocks as the cluster's: while the cluster's writes wait for
         * the budget, a moving HUD frame goes packed, in fewer bytes, so with
         * both shown neither starves the other; alone, the HUD goes exact */
        fc.vpp_scale = false;   /* the HUD scales whole frames */
        fc.always_packed = false;   /* cluster map only */
        hud_.reset(new MapFeed(fc));
        hud_->set_frame_size(frame_w_, frame_h_, hud_part_);
        hud_->set_stream(live_, frozen_, picture_);
        hud_->changed(id_);
        update_hud_popup(last_poll_ms_);
        send_hud_card();
        log_info("hud: on, at most %u frames a second", hud_fps_);
    }
    if (cluster_on != !!cluster_) {
        /* off, its connection closes: the renderer drops its layer and the
         * KOMBI shows its own content again */
        if (cluster_on) {
            cluster_.reset(new MapFeed(base_));
            cluster_->set_frame_size(frame_w_, frame_h_);
            cluster_->set_stream(live_, frozen_, picture_);
            send_card();
            if (hud_ && hud_->latest(&copy_))
                cluster_->hold(&copy_, id_);
        } else {
            if (hud_ && hud_->picture_elsewhere() && cluster_->latest(&copy_))
                hud_->hold(&copy_, id_);
            cluster_.reset();
        }
        log_info("cluster: %s", cluster_on ? "on" : "off");
    }
    if (!hud_on && hud_) {
        /* its connection closes: the renderer drops its layer and lets the
         * HUD's slot go */
        hud_.reset();
        copy_ = std::vector<uint8_t>();
        log_info("hud: off");
    }
}

void MapFeeds::set_cluster(bool on)
{
    cluster_on_ = on;
    follow();
}

void MapFeeds::set_hud(bool on)
{
    hud_on_ = on;
    follow();
}

void MapFeeds::set_hud_nav_only(bool on)
{
    if (on == base_.hud_nav_only)
        return;
    base_.hud_nav_only = on;
    log_info("hud: %s", on ? "navigation-only mode (projects only while navigating)" : "always-on HUD target");
    follow();
}

void MapFeeds::set_nav_guiding(bool guiding, int64_t now_ms)
{
    last_poll_ms_ = now_ms;
    if (guiding || maneuver_.kind != Maneuver::None)
        nav_hold_until_ms_ = now_ms + 4000;
    nav_guiding_ = guiding;
    if (base_.hud_nav_only)
        follow();
}

void MapFeeds::set_bmw_route(bool on)
{
    if (on == bmw_route_)
        return;
    bmw_route_ = on;
    log_info(on ? "BMW's route guides: the map steps aside on the cluster and the HUD"
                : "BMW's route ends: the map back where Show on puts it");
    follow();
}

bool MapFeeds::wants_frames() const
{
    return cluster_ || (hud_ && hud_->takes_frames());
}

bool MapFeeds::unseen() const
{
    const bool hud = hud_ && hud_->takes_frames();
    return (cluster_ || hud) && (!cluster_ || cluster_->unseen()) && (!hud || hud_->unseen());
}

void MapFeeds::set_picture_coming(bool coming)
{
    for (MapFeed *f : {cluster_.get(), hud_.get()})
        if (f)
            f->set_picture_coming(coming);
}

void MapFeeds::set_hud_width(unsigned pct)
{
    base_.hud_width_pct = pct;
    if (hud_)
        hud_->set_hud_width(pct);
}

void MapFeeds::set_hud_offset(int dx, int dy)
{
    base_.hud_offset_x = dx;
    base_.hud_offset_y = dy;
    if (!hud_)
        return;
    hud_->set_hud_offset(dx, dy);
}

void MapFeeds::set_hud_keep_shown(bool keep)
{
    base_.hud_keep_shown = keep;
    if (hud_)
        hud_->set_hud_keep_shown(keep);
}

void MapFeeds::set_hud_filter(const HudFilter &f)
{
    base_.hud_filter = f;
    if (!hud_)
        return;
    hud_->set_hud_filter(f);
    /* Push static frame copy from cluster immediately so live slider tweaks
     * take effect on parked cars without waiting for map movement. */
    if (cluster_ && hud_->takes_frames() && hud_->picture_elsewhere() && cluster_->latest(&copy_))
        hud_->offer(&copy_, id_, last_poll_ms_);
}

void MapFeeds::set_hud_map_mode(int mode)
{
    if (mode < 0 || mode > 2)
        return;
    base_.hud_map_mode = mode;
    update_hud_popup(last_poll_ms_);
}

void MapFeeds::set_hud_trigger_m(int metres)
{
    if (metres < 50 || metres > 2000)
        return;
    base_.hud_trigger_m = metres;
    update_hud_popup(last_poll_ms_);
}

void MapFeeds::set_hud_zoom(bool on)
{
    base_.hud_zoom = on;
    if (hud_)
        hud_->set_hud_zoom(on);
}

void MapFeeds::set_hud_zoom_pct(unsigned pct)
{
    if (pct < 110) pct = 110;
    if (pct > 220) pct = 220;
    base_.hud_zoom_pct = pct;
    if (hud_)
        hud_->set_hud_zoom_pct(pct);
}

void MapFeeds::set_hud_crop_left(unsigned pct)
{
    if (pct > 45) pct = 45;
    base_.hud_crop_left = pct;
    if (hud_)
        hud_->set_hud_crop_left(pct);
}

void MapFeeds::set_hud_crop_right(unsigned pct)
{
    if (pct > 45) pct = 45;
    base_.hud_crop_right = pct;
    if (hud_)
        hud_->set_hud_crop_right(pct);
}

void MapFeeds::set_hud_ceil_y(unsigned px)
{
    if (px > 240) px = 240;
    base_.hud_ceil_y = px;
    if (hud_)
        hud_->set_hud_ceil_y(px);
}

void MapFeeds::set_hud_floor_y(unsigned px)
{
    if (px > 200) px = 200;
    base_.hud_floor_y = px;
    if (hud_)
        hud_->set_hud_floor_y(px);
}

void MapFeeds::set_hud_fps(unsigned fps)
{
    if (fps < 5) fps = 5;
    if (fps > 30) fps = 30;
    hud_fps_ = fps;
    if (hud_)
        hud_->set_fps(fps);
}

void MapFeeds::set_hud_card(bool on)
{
    base_.hud_card = on;
    send_hud_card();
}

void MapFeeds::set_hud_show_arrow(bool on)
{
    base_.hud_show_arrow = on;
    send_hud_card();
}

void MapFeeds::set_hud_show_road(bool on)
{
    base_.hud_show_road = on;
    send_hud_card();
}

void MapFeeds::set_hud_show_eta(bool on)
{
    base_.hud_show_eta = on;
    send_hud_card();
}

void MapFeeds::set_hud_show_lanes(bool on)
{
    base_.hud_show_lanes = on;
    send_hud_card();
}

void MapFeeds::set_hud_lanes_anchor(unsigned anchor)
{
    base_.hud_lanes_anchor = anchor ? 1u : 0u;
    if (hud_)
        hud_->set_hud_lanes_anchor(base_.hud_lanes_anchor);
}

void MapFeeds::set_hud_lanes_style(unsigned style)
{
    base_.hud_lanes_style = style ? 1u : 0u;
    send_hud_card();
}

void MapFeeds::set_vision_lanes(const std::string &spec, const std::vector<uint8_t> *raw_rgba,
                                unsigned raw_w, unsigned raw_h, bool has_unclassified)
{
    vision_lane_spec_ = spec;
    vision_lane_unclass_ = has_unclassified;
    if (raw_rgba && raw_w > 0 && raw_h > 0 && raw_rgba->size() == (size_t)raw_w * raw_h * 4) {
        vision_lane_raw_ = *raw_rgba;
        vision_lane_rw_ = raw_w;
        vision_lane_rh_ = raw_h;
    } else {
        vision_lane_raw_.clear();
        vision_lane_rw_ = 0;
        vision_lane_rh_ = 0;
    }
    send_hud_card();
}

void MapFeeds::set_hud_card_plate(bool dark_plate)
{
    base_.hud_card_plate = dark_plate;
    lane_scan_ms_ = 0;
    send_hud_card();
}

void MapFeeds::set_hud_card_size(unsigned pct)
{
    if (pct < 75) pct = 75;
    if (pct > 150) pct = 150;
    base_.hud_card_size = pct;
}

void MapFeeds::set_hud_card_offset(int dx, int dy)
{
    if (dx < -400) dx = -400;
    if (dx > 400) dx = 400;
    if (dy < -240) dy = -240;
    if (dy > 480) dy = 480;
    base_.hud_card_x = dx;
    base_.hud_card_y = dy;
    if (hud_)
        hud_->set_hud_card_layout(base_.hud_card_x, base_.hud_card_y, base_.hud_card_swap,
                                  base_.hud_arrow_size, base_.hud_arrow_x, base_.hud_arrow_y,
                                  base_.hud_road_size, base_.hud_road_x, base_.hud_road_y,
                                  base_.hud_eta_size, base_.hud_eta_x, base_.hud_eta_y);
}

void MapFeeds::set_hud_card_swap(bool swap)
{
    base_.hud_card_swap = swap;
    if (hud_)
        hud_->set_hud_card_layout(base_.hud_card_x, base_.hud_card_y, base_.hud_card_swap,
                                  base_.hud_arrow_size, base_.hud_arrow_x, base_.hud_arrow_y,
                                  base_.hud_road_size, base_.hud_road_x, base_.hud_road_y,
                                  base_.hud_eta_size, base_.hud_eta_x, base_.hud_eta_y);
}

void MapFeeds::set_hud_arrow_size(unsigned pct)
{
    if (pct < 75) pct = 75;
    if (pct > 200) pct = 200;
    base_.hud_arrow_size = pct;
    if (hud_)
        hud_->set_hud_card_layout(base_.hud_card_x, base_.hud_card_y, base_.hud_card_swap,
                                  base_.hud_arrow_size, base_.hud_arrow_x, base_.hud_arrow_y,
                                  base_.hud_road_size, base_.hud_road_x, base_.hud_road_y,
                                  base_.hud_eta_size, base_.hud_eta_x, base_.hud_eta_y);
}

void MapFeeds::set_hud_arrow_offset(int dx, int dy)
{
    if (dx < -400) dx = -400;
    if (dx > 560) dx = 560;
    if (dy < -240) dy = -240;
    if (dy > 480) dy = 480;
    base_.hud_arrow_x = dx;
    base_.hud_arrow_y = dy;
    if (hud_)
        hud_->set_hud_card_layout(base_.hud_card_x, base_.hud_card_y, base_.hud_card_swap,
                                  base_.hud_arrow_size, base_.hud_arrow_x, base_.hud_arrow_y,
                                  base_.hud_road_size, base_.hud_road_x, base_.hud_road_y,
                                  base_.hud_eta_size, base_.hud_eta_x, base_.hud_eta_y);
}

void MapFeeds::set_hud_road_size(unsigned pct)
{
    if (pct < 75) pct = 75;
    if (pct > 150) pct = 150;
    base_.hud_road_size = pct;
    if (hud_)
        hud_->set_hud_card_layout(base_.hud_card_x, base_.hud_card_y, base_.hud_card_swap,
                                  base_.hud_arrow_size, base_.hud_arrow_x, base_.hud_arrow_y,
                                  base_.hud_road_size, base_.hud_road_x, base_.hud_road_y,
                                  base_.hud_eta_size, base_.hud_eta_x, base_.hud_eta_y);
}

void MapFeeds::set_hud_road_offset(int dx, int dy)
{
    if (dx < -480) dx = -480;
    if (dx > 480) dx = 480;
    if (dy < -240) dy = -240;
    if (dy > 480) dy = 480;
    base_.hud_road_x = dx;
    base_.hud_road_y = dy;
    if (hud_)
        hud_->set_hud_card_layout(base_.hud_card_x, base_.hud_card_y, base_.hud_card_swap,
                                  base_.hud_arrow_size, base_.hud_arrow_x, base_.hud_arrow_y,
                                  base_.hud_road_size, base_.hud_road_x, base_.hud_road_y,
                                  base_.hud_eta_size, base_.hud_eta_x, base_.hud_eta_y);
}

void MapFeeds::set_hud_eta_size(unsigned pct)
{
    if (pct < 75) pct = 75;
    if (pct > 150) pct = 150;
    base_.hud_eta_size = pct;
    if (hud_)
        hud_->set_hud_card_layout(base_.hud_card_x, base_.hud_card_y, base_.hud_card_swap,
                                  base_.hud_arrow_size, base_.hud_arrow_x, base_.hud_arrow_y,
                                  base_.hud_road_size, base_.hud_road_x, base_.hud_road_y,
                                  base_.hud_eta_size, base_.hud_eta_x, base_.hud_eta_y);
}

void MapFeeds::set_hud_eta_offset(int dx, int dy)
{
    if (dx < -640) dx = -640;
    if (dx > 480) dx = 480;
    if (dy < -240) dy = -240;
    if (dy > 480) dy = 480;
    base_.hud_eta_x = dx;
    base_.hud_eta_y = dy;
    if (hud_)
        hud_->set_hud_card_layout(base_.hud_card_x, base_.hud_card_y, base_.hud_card_swap,
                                  base_.hud_arrow_size, base_.hud_arrow_x, base_.hud_arrow_y,
                                  base_.hud_road_size, base_.hud_road_x, base_.hud_road_y,
                                  base_.hud_eta_size, base_.hud_eta_x, base_.hud_eta_y);
}

void MapFeeds::set_hud_arrow_col(unsigned col)
{
    base_.hud_arrow_col = col < kCardColorCount ? col : 0;
    lane_scan_ms_ = 0;
    send_hud_card();
}

void MapFeeds::set_hud_text_col(unsigned col)
{
    base_.hud_text_col = col < kCardColorCount ? col : 0;
    send_hud_card();
}

void MapFeeds::set_hud_speed_arrow(bool on)
{
    base_.hud_speed_arrow = on;
    if (!on) {
        live_lane_active_ = false;
        lane_hits_ = 0;
        lane_scan_ms_ = 0;
        lane_hold_until_ms_ = 0;
        live_lane_px_.clear();
        live_lane_w_ = 0;
        live_lane_h_ = 0;
    } else {
        lane_scan_ms_ = 0;
    }
    send_hud_card();
}

void MapFeeds::set_hud_speed_arrow_size(unsigned pct)
{
    if (pct < 60) pct = 60;
    if (pct > 160) pct = 160;
    base_.hud_speed_arrow_size = pct;
    if (hud_)
        hud_->set_hud_speed_arrow_size(pct);
}

void MapFeeds::set_hud_speed_arrow_offset(int dx, int dy)
{
    if (dx < -400) dx = -400;
    if (dx > 400) dx = 400;
    if (dy < -420) dy = -420;
    if (dy > 420) dy = 420;
    base_.hud_speed_arrow_x = dx;
    base_.hud_speed_arrow_y = dy;
    if (hud_)
        hud_->set_hud_speed_arrow_offset(dx, dy);
}

void MapFeeds::set_hud_preview(bool on, int64_t now_ms)
{
    hud_preview_ = on;
    last_poll_ms_ = now_ms;
    if (base_.hud_nav_only)
        follow();
    update_hud_popup(now_ms);
    send_hud_card();
}

void MapFeeds::set_turn_card(bool on, bool top)
{
    card_on_ = on;
    card_top_ = top;
    send_card();
}

void MapFeeds::set_turn_card_size(unsigned pct)
{
    card_size_pct_ = pct;
    send_card();
}

void MapFeeds::set_turn_card_alpha(unsigned pct)
{
    base_.turn_card_alpha = pct > 100 ? 100 : pct;
    send_card();
}

void MapFeeds::set_turn_card_arrow_col(unsigned col)
{
    base_.turn_card_arrow_col = col < kCardColorCount ? col : 0;
    send_card();
}

void MapFeeds::set_turn_card_text_col(unsigned col)
{
    base_.turn_card_text_col = col < kCardColorCount ? col : 0;
    send_card();
}

void MapFeeds::set_turn_card_top_offset(int dx, int dy)
{
    if (dx < -320) dx = -320;
    if (dx > 320) dx = 320;
    if (dy < -160) dy = -160;
    if (dy > 240) dy = 240;
    base_.turn_card_top_x = dx;
    base_.turn_card_top_y = dy;
    send_card();
}

void MapFeeds::set_turn_card_bot_offset(int dx, int dy)
{
    if (dx < -320) dx = -320;
    if (dx > 320) dx = 320;
    if (dy < -240) dy = -240;
    if (dy > 160) dy = 160;
    base_.turn_card_bot_x = dx;
    base_.turn_card_bot_y = dy;
    send_card();
}

void MapFeeds::set_maneuver(const Maneuver &m)
{
    const bool dist_changed = maneuver_distance_m(m) != maneuver_distance_m(maneuver_);
    if (m == maneuver_ && !dist_changed)
        return;
    maneuver_ = m;
    if (m.kind != Maneuver::None)
        nav_hold_until_ms_ = last_poll_ms_ + 4000;
    if (base_.hud_nav_only)
        follow();
    send_card();
    update_hud_popup(last_poll_ms_);
    send_hud_card();
}

void MapFeeds::send_hud_card()
{
    if (!hud_)
        return;
    if (!base_.hud_card || maneuver_.kind == Maneuver::None) {
        hud_->set_hud_arrow(nullptr, 0, 0);
        hud_->set_hud_road(nullptr, 0, 0);
        hud_->set_hud_eta(nullptr, 0, 0);
        hud_->set_hud_speed_arrow(nullptr, 0, 0);
    } else {
        unsigned aw = 0, ah = 0, rw = 0, rh = 0, ew = 0, eh = 0, lw = 0, lh = 0;
        if (base_.hud_show_arrow) {
            render_hud_arrow(maneuver_, &hud_arrow_, &aw, &ah, base_.hud_card_plate, base_.hud_arrow_col);
            hud_->set_hud_arrow(&hud_arrow_, aw, ah);
        } else {
            hud_->set_hud_arrow(nullptr, 0, 0);
        }
        if (base_.hud_show_road) {
            render_hud_road(maneuver_, &hud_road_, &rw, &rh, base_.hud_card_plate, base_.hud_text_col);
            if (rw && rh && !hud_road_.empty())
                hud_->set_hud_road(&hud_road_, rw, rh);
            else
                hud_->set_hud_road(nullptr, 0, 0);
        } else {
            hud_->set_hud_road(nullptr, 0, 0);
        }
        if (base_.hud_show_eta) {
            render_hud_eta(maneuver_, &hud_eta_, &ew, &eh, base_.hud_card_plate, base_.hud_text_col);
            if (ew && eh && !hud_eta_.empty())
                hud_->set_hud_eta(&hud_eta_, ew, eh);
            else
                hud_->set_hud_eta(nullptr, 0, 0);
        } else {
            hud_->set_hud_eta(nullptr, 0, 0);
        }
        if (base_.hud_show_lanes) {
            const bool have_native = !maneuver_.lanes.empty();
            const bool have_vis_spec = !vision_lane_spec_.empty();
            const bool have_vis_raw = !vision_lane_raw_.empty() && vision_lane_rw_ > 0 && vision_lane_rh_ > 0;
            /* For Amap CID vision (no native iAP2 lanes), always prefer our crisp anti-aliased
             * real Amap cutout whenever available so arrows & variable lanes are 100% accurate
             * (even if a legacy map.state.conf still has hud_lanes_style=0). */
            const bool use_raw = !have_native && have_vis_raw;
            if (have_native) {
                render_hud_lanes(maneuver_, &hud_speed_arrow_, &lw, &lh, base_.hud_card_plate, base_.hud_arrow_col);
            } else if (use_raw) {
                /* Scale Amap raw cutout to glyph height 38 px centered inside the 52 px
                 * HUD lane canvas (7 px top/bottom pad), matching vector lane arrows and
                 * stock speed/ETA visual height 1:1 at 100% scale! */
                lh = kHudLanesH;
                const unsigned draw_h = 38;
                const unsigned y_pad = (lh - draw_h) / 2;
                unsigned tw = (unsigned)std::lround((double)vision_lane_rw_ * (double)draw_h / (double)vision_lane_rh_);
                if (tw < 44) tw = 44;
                if (tw > 320) tw = 320;
                tw &= ~1u;
                lw = tw;
                hud_speed_arrow_.assign((size_t)lw * lh * 4, 0);
                static const uint8_t kPal[6][3] = {
                    {255, 255, 255}, {92, 225, 255}, {56, 242, 140},
                    {255, 179, 44},  {255, 232, 74}, {255, 90, 82},
                };
                const uint8_t *pal = kPal[base_.hud_arrow_col < 6 ? base_.hud_arrow_col : 0];
                for (unsigned dy = 0; dy < draw_h; dy++) {
                    const float sy = ((float)dy + 0.5f) * (float)vision_lane_rh_ / (float)draw_h - 0.5f;
                    const int y0 = std::max(0, std::min((int)vision_lane_rh_ - 1, (int)std::floor(sy)));
                    const int y1 = std::min((int)vision_lane_rh_ - 1, y0 + 1);
                    const float fy = std::max(0.0f, std::min(1.0f, sy - (float)y0));
                    for (unsigned dx = 0; dx < lw; dx++) {
                        const float sx = ((float)dx + 0.5f) * (float)vision_lane_rw_ / (float)lw - 0.5f;
                        const int x0 = std::max(0, std::min((int)vision_lane_rw_ - 1, (int)std::floor(sx)));
                        const int x1 = std::min((int)vision_lane_rw_ - 1, x0 + 1);
                        const float fx = std::max(0.0f, std::min(1.0f, sx - (float)x0));
                        const uint8_t *p00 = &vision_lane_raw_[((size_t)y0 * vision_lane_rw_ + (size_t)x0) * 4];
                        const uint8_t *p10 = &vision_lane_raw_[((size_t)y0 * vision_lane_rw_ + (size_t)x1) * 4];
                        const uint8_t *p01 = &vision_lane_raw_[((size_t)y1 * vision_lane_rw_ + (size_t)x0) * 4];
                        const uint8_t *p11 = &vision_lane_raw_[((size_t)y1 * vision_lane_rw_ + (size_t)x1) * 4];
                        const float w00 = (1.0f - fx) * (1.0f - fy) * (float)p00[3];
                        const float w10 = fx * (1.0f - fy) * (float)p10[3];
                        const float w01 = (1.0f - fx) * fy * (float)p01[3];
                        const float w11 = fx * fy * (float)p11[3];
                        const float wsum = w00 + w10 + w01 + w11;
                        const float a_bilin = (1.0f - fy) * ((1.0f - fx) * p00[3] + fx * p10[3])
                                            + fy * ((1.0f - fx) * p01[3] + fx * p11[3]);
                        uint8_t *dst = &hud_speed_arrow_[((size_t)(dy + y_pad) * lw + (size_t)dx) * 4];
                        if (a_bilin < 20.0f || wsum <= 1.0f) {
                            dst[0] = dst[1] = dst[2] = dst[3] = 0;
                        } else {
                            /* Alpha-weighted bilinear luma prevents dark edge halos around white arrows,
                             * paired with per-lane uniform coloring: recommended = pure pal (white),
                             * non-recommended = crisp uniform cool silver-blue {126,186,214} matching vector lanes. */
                            const float lum_true = (p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11) / wsum;
                            const bool is_active = (lum_true >= 200.0f);
                            if (is_active) {
                                dst[0] = pal[0];
                                dst[1] = pal[1];
                                dst[2] = pal[2];
                                dst[3] = (uint8_t)std::min(255.0f, a_bilin * 1.08f);
                            } else {
                                dst[0] = 126;
                                dst[1] = 186;
                                dst[2] = 214;
                                dst[3] = (uint8_t)std::min(210.0f, a_bilin * 1.05f);
                            }
                        }
                    }
                }
            } else if (have_vis_spec) {
                Maneuver vm = maneuver_;
                vm.lanes = vision_lane_spec_;
                render_hud_lanes(vm, &hud_speed_arrow_, &lw, &lh, base_.hud_card_plate, base_.hud_arrow_col);
            }
            if (lw && lh && !hud_speed_arrow_.empty())
                hud_->set_hud_speed_arrow(&hud_speed_arrow_, lw, lh);
            else
                hud_->set_hud_speed_arrow(nullptr, 0, 0);
        } else {
            hud_->set_hud_speed_arrow(nullptr, 0, 0);
        }
    }
    hud_->set_hud_card_layout(base_.hud_card_x, base_.hud_card_y, base_.hud_card_swap,
                              base_.hud_arrow_size, base_.hud_arrow_x, base_.hud_arrow_y,
                              base_.hud_road_size, base_.hud_road_x, base_.hud_road_y,
                              base_.hud_eta_size, base_.hud_eta_x, base_.hud_eta_y);
}

void MapFeeds::scan_live_lane_bar(const std::vector<uint8_t> * /*atlas*/, int64_t /*now_ms*/) {}
void MapFeeds::expire_live_lane_bar(int64_t /*now_ms*/) {}

void MapFeeds::update_hud_popup(int64_t now_ms)
{
    bool allowed = true;
    if (base_.hud_map_mode == 0) {
        allowed = true;
        hud_popup_active_ = false;
    } else if (base_.hud_map_mode == 2) {
        allowed = hud_preview_;
        hud_popup_active_ = hud_preview_;
    } else {
        /* Mode 1: Smart Junction Popup with hysteresis + 2.5 s post-turn hold */
        if (hud_preview_) {
            hud_popup_active_ = true;
        } else {
            const int dm = maneuver_distance_m(maneuver_);
            const int trig = base_.hud_trigger_m;
            const int hyst = std::min(100, std::max(30, trig / 4));
            if (maneuver_.kind != Maneuver::None && dm >= 0 && dm <= trig) {
                hud_popup_active_ = true;
                hud_popup_hold_until_ms_ = now_ms + 2500;
            } else if (hud_popup_active_) {
                if (maneuver_.kind != Maneuver::None && dm >= 0 && dm <= trig + hyst)
                    hud_popup_hold_until_ms_ = now_ms + 2500;
                else if (maneuver_.kind == Maneuver::None || now_ms >= hud_popup_hold_until_ms_)
                    hud_popup_active_ = false;
            }
        }
        allowed = hud_popup_active_;
    }
    if (hud_) {
        const bool was = hud_->hud_map_allowed();
        hud_->set_hud_map_allowed(allowed);
        if (allowed && !was && cluster_ && hud_->takes_frames() && cluster_->latest(&copy_))
            hud_->offer(&copy_, id_, now_ms);
    }
}

bool MapFeeds::compact_card() const
{
    return !card_top_ && !(cluster_ && cluster_->card_top_only());
}

void MapFeeds::send_card()
{
    if (!cluster_)
        return;
    card_compact_ = compact_card();
    /* none to draw, or no map to draw it over: nothing rendered */
    if (!card_on_ || maneuver_.kind == Maneuver::None || !card_has_map()) {
        cluster_->set_card(nullptr, 0, 0, 0, 0);
        return;
    }
    /* below the arrow the compact card, clear of the phone's street name
     * (turn_card.h) */
    const bool compact = card_compact_;
    const unsigned h = compact ? kTurnCardCompactH : kTurnCardH;
    const unsigned w = render_turn_card(maneuver_, &card_, compact, card_size_pct_, base_.turn_card_alpha,
                                        base_.turn_card_arrow_col, base_.turn_card_text_col);
    const int off_x = compact ? base_.turn_card_bot_x : base_.turn_card_top_x;
    const int off_y = compact ? base_.turn_card_bot_y : base_.turn_card_top_y;
    int cx = kTurnCardX + (int)(kTurnCardW - w) / 2 + off_x;
    int cy = (compact ? kTurnCardBottomY : kTurnCardTopY) + off_y;
    const int max_x = std::max(0, (int)frame_w_ - (int)w);
    const int max_y = std::max(0, (int)frame_h_ - (int)h);
    cx = cx < 0 ? 0 : cx > max_x ? max_x : cx;
    cy = cy < 0 ? 0 : cy > max_y ? max_y : cy;
    cluster_->set_card(&card_, w, h, cx, cy, card_size_pct_, compact);
}

void MapFeeds::set_guide_hold(bool hold)
{
    base_.guide_hold = hold;
    if (cluster_)
        cluster_->set_guide_hold(hold);
}

size_t MapFeeds::poll_fds(std::vector<pollfd> *fds) const
{
    const size_t first = fds->size();
    for (const MapFeed *f : {cluster_.get(), hud_.get()})
        if (f) {
            fds->push_back(pollfd{f->fd(), (short)(f->fd() >= 0 ? (POLLIN | (f->wants_write() ? POLLOUT : 0)) : 0), 0});
            if (f->scale_fd() >= 0)
                fds->push_back(pollfd{f->scale_fd(), POLLIN, 0});
        }
    return first;
}

bool MapFeeds::connected() const
{
    return (!cluster_ || cluster_->connected()) && (!hud_ || hud_->connected());
}

bool MapFeeds::scaling_busy() const
{
    return (cluster_ && cluster_->scaling_busy()) || (hud_ && hud_->scaling_busy());
}

void MapFeeds::poll(int64_t now_ms)
{
    last_poll_ms_ = now_ms;
    if (base_.hud_nav_only)
        follow();
    update_hud_popup(now_ms);
    expire_live_lane_bar(now_ms);
    if (cluster_)
        cluster_->poll(now_ms);
    if (hud_)
        hud_->poll(now_ms);
    follow_card();
    feed_hud(now_ms);
}

bool MapFeeds::poll(int64_t now_ms, const std::vector<pollfd> &fds, size_t first)
{
    last_poll_ms_ = now_ms;
    if (base_.hud_nav_only)
        follow();
    update_hud_popup(now_ms);
    expire_live_lane_bar(now_ms);
    bool renderer_ev = false;
    auto revents_for = [&](const MapFeed *f) -> short {
        const int fd = f->fd();
        if (fd < 0)
            return 0;
        for (size_t i = first; i < fds.size(); i++)
            if (fds[i].fd == fd)
                return fds[i].revents;
        return POLLIN | POLLOUT;   /* newly created since poll_fds() */
    };
    for (MapFeed *f : {cluster_.get(), hud_.get()}) {
        if (!f)
            continue;
        const bool was_conn = f->connected();
        const short rev = revents_for(f);
        f->poll(now_ms, rev);
        if ((rev & (POLLIN | POLLHUP | POLLERR)) || f->connected() != was_conn)
            renderer_ev = true;
    }
    follow_card();
    feed_hud(now_ms);
    return renderer_ev;
}

void MapFeeds::follow_card()
{
    if (cluster_ && card_compact_ != compact_card())
        send_card();
}

void MapFeeds::feed_hud(int64_t now_ms)
{
    if (cluster_ && hud_ && hud_->takes_frames() && hud_->wants_picture(now_ms) && cluster_->latest(&copy_))
        hud_->offer(&copy_, id_, now_ms);
}

int64_t MapFeeds::wake_in_ms(int64_t now_ms) const
{
    const int64_t c = cluster_ ? cluster_->wake_in_ms(now_ms) : -1, h = hud_ ? hud_->wake_in_ms(now_ms) : -1;
    return c < 0 ? h : h < 0 ? c : std::min(c, h);
}

void MapFeeds::set_frame_size(uint32_t w, uint32_t h, const HudPart &hud)
{
    frame_w_ = w;
    frame_h_ = h;
    hud_part_ = hud;
    for (MapFeed *f : {cluster_.get(), hud_.get()})
        if (f)
            f->set_frame_size(w, h, hud);
}

/* The cluster's without a copy. The HUD's copy of a new picture is made
 * only when its scale is due (feed_hud), so a still map, and pictures
 * between two of its frames, cost the HUD nothing. The HUD alone takes the
 * frame itself. */
void MapFeeds::offer(std::vector<uint8_t> *atlas, uint64_t id, int64_t now_ms)
{
    id_ = id;
    scan_live_lane_bar(atlas, now_ms);
    if (!cluster_) {
        if (hud_ && hud_->takes_frames())
            hud_->offer(atlas, id, now_ms);
        return;
    }
    cluster_->offer(atlas, id, now_ms);
    if (hud_)
        hud_->changed(id);
    feed_hud(now_ms);
}

void MapFeeds::offer_part(std::vector<uint8_t> *atlas, uint64_t id, const OutputPart &part, int64_t now_ms)
{
    id_ = id;
    if (cluster_)
        cluster_->offer_part(atlas, id, part, now_ms);
}

void MapFeeds::offer_picture(const std::shared_ptr<const cr::Picture> &picture, uint64_t id, const OutputPart &part,
                             int64_t now_ms)
{
    id_ = id;
    if (cluster_)
        cluster_->offer_picture(picture, id, part, now_ms);
    if (hud_)
        hud_->changed(id);
}

void MapFeeds::repeat(uint64_t id, int64_t now_ms)
{
    id_ = id;
    if (cluster_)
        cluster_->repeat(id, now_ms);
    if (hud_)
        hud_->repeat(id, now_ms);
    feed_hud(now_ms);
}

bool MapFeeds::latest(std::vector<uint8_t> *out, uint32_t *w, uint32_t *h, uint64_t *id) const
{
    if (!(cluster_ && cluster_->latest(out)) && !(hud_ && hud_->latest(out)))
        return false;
    *w = frame_w_;
    *h = frame_h_;
    *id = id_;
    /* a layer still at the size before has that size's picture */
    return out->size() == (size_t)frame_w_ * frame_h_ * 3 / 2;
}

void MapFeeds::set_stream(bool live, bool frozen, Picture picture)
{
    const bool was = live_ && !frozen_ && picture_ == Picture::Shown;
    live_ = live;
    frozen_ = frozen;
    picture_ = picture;
    if (cluster_)
        cluster_->set_stream(live, frozen, picture);
    if (hud_)
        hud_->set_stream(live, frozen, picture);
    const bool now_shown = live && !frozen && picture == Picture::Shown;
    if (!now_shown) {
        lane_hits_ = 0;
        lane_scan_ms_ = 0;
        lane_hold_until_ms_ = 0;
        if (live_lane_active_) {
            live_lane_active_ = false;
            live_lane_px_.clear();
            live_lane_w_ = 0;
            live_lane_h_ = 0;
            send_hud_card();
        }
    }
    if (was != now_shown)
        send_card();   /* the card with the map */
}

FeedStatus MapFeeds::status(const std::string &decode, const std::string &stream) const
{
    FeedStatus s;
    if (cluster_) {
        s = cluster_->status(decode, stream);
    } else {
        s.state = "off";
        s.target = base_.target;
        s.page = decode;
        s.guide_hold = base_.guide_hold;
    }
    s.cluster = cluster_on_;
    s.hud = hud_on_;
    s.hud_nav_only = base_.hud_nav_only;
    s.bmw_route = bmw_route_;
    if (!hud_) {
        s.hud_state = (hud_on_ && !bmw_route_ && base_.hud_nav_only) ? "nav_wait" : "off";
    } else {
        const FeedStatus h = hud_->status(decode, stream);
        s.hud_state = h.disabled ? "disabled" : h.state;
        s.hud_standard_pct = h.hud_standard_pct;
        s.hud_max_pct = h.hud_max_pct;
        s.hud_room_x = h.hud_room_x;
        s.hud_room_y = h.hud_room_y;
        if (!cluster_) {
            s.upload_cap_kb = h.upload_cap_kb;
            s.upload_reason = h.upload_reason;
        }
    }
    /* as shown: held to the widest once the renderer says it */
    s.hud_width_pct = s.hud_max_pct && base_.hud_width_pct > s.hud_max_pct ? s.hud_max_pct : base_.hud_width_pct;
    s.hud_fps = hud_fps_;
    s.hud_keep_shown = base_.hud_keep_shown;
    s.hud_offset_x = hud_ ? hud_->hud_offset_x() : base_.hud_offset_x;
    s.hud_offset_y = hud_ ? hud_->hud_offset_y() : base_.hud_offset_y;
    s.hud_map_mode = base_.hud_map_mode;
    s.hud_trigger_m = base_.hud_trigger_m;
    s.hud_zoom = base_.hud_zoom;
    s.hud_zoom_pct = base_.hud_zoom_pct;
    s.hud_crop_left = base_.hud_crop_left;
    s.hud_crop_right = base_.hud_crop_right;
    s.hud_ceil_y = base_.hud_ceil_y;
    s.hud_floor_y = base_.hud_floor_y;
    s.hud_card = base_.hud_card;
    s.hud_show_arrow = base_.hud_show_arrow;
    s.hud_show_road = base_.hud_show_road;
    s.hud_show_eta = base_.hud_show_eta;
    s.hud_show_lanes = base_.hud_show_lanes;
    s.hud_lanes_anchor = base_.hud_lanes_anchor;
    s.hud_lanes_style = base_.hud_lanes_style;
    s.hud_card_plate = base_.hud_card_plate;
    s.hud_card_size = base_.hud_card_size;
    s.hud_card_x = base_.hud_card_x;
    s.hud_card_y = base_.hud_card_y;
    s.hud_card_swap = base_.hud_card_swap;
    s.hud_arrow_size = base_.hud_arrow_size;
    s.hud_arrow_x = base_.hud_arrow_x;
    s.hud_arrow_y = base_.hud_arrow_y;
    s.hud_road_size = base_.hud_road_size;
    s.hud_road_x = base_.hud_road_x;
    s.hud_road_y = base_.hud_road_y;
    s.hud_eta_size = base_.hud_eta_size;
    s.hud_eta_x = base_.hud_eta_x;
    s.hud_eta_y = base_.hud_eta_y;
    s.hud_arrow_col = base_.hud_arrow_col;
    s.hud_text_col = base_.hud_text_col;
    s.hud_speed_arrow = base_.hud_speed_arrow;
    s.hud_speed_arrow_size = base_.hud_speed_arrow_size;
    s.hud_speed_arrow_x = base_.hud_speed_arrow_x;
    s.hud_speed_arrow_y = base_.hud_speed_arrow_y;
    s.turn_card_alpha = base_.turn_card_alpha;
    s.turn_card_arrow_col = base_.turn_card_arrow_col;
    s.turn_card_text_col = base_.turn_card_text_col;
    s.turn_card_top_x = base_.turn_card_top_x;
    s.turn_card_top_y = base_.turn_card_top_y;
    s.turn_card_bot_x = base_.turn_card_bot_x;
    s.turn_card_bot_y = base_.turn_card_bot_y;
    s.hud_filter = base_.hud_filter;
    s.hud_popup_active = hud_popup_active_;
    s.hud_preview = hud_preview_;
    return s;
}

void MapFeeds::request_report()
{
    if (cluster_)
        cluster_->request_report();
    if (hud_)
        hud_->request_report();
}

std::string MapFeeds::report() const
{
    char line[96];
    std::snprintf(line, sizeof line, "pictures: cluster=%llu hud=%llu\n",
                  (unsigned long long)(cluster_ ? cluster_->offered() : 0), (unsigned long long)(hud_ ? hud_->offered() : 0));
    return line + (cluster_ ? cluster_->report() : std::string()) + (hud_ ? "--- hud\n" + hud_->report() : std::string());
}

}  // namespace woc
