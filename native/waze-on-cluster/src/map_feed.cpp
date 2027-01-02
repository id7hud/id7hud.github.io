// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Robert Nisipeanu
#include "map_feed.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

#include "log.h"
#include "map_geometry.h"

namespace woc {

const char *const MapFeed::kWaiting = "Waiting for the phone's map";
const char *const MapFeed::kHostHidden = "hidden by the app it is shown in";

namespace {

/* The size of a target in the renderer's hello ("map:1088x480,panel:..."). */
bool target_size(const std::string &targets, const std::string &name, uint32_t *w, uint32_t *h)
{
    std::stringstream ss(targets);
    std::string t;
    while (std::getline(ss, t, ',')) {
        const size_t colon = t.find(':');
        if (colon == std::string::npos || t.compare(0, colon, name) != 0 || colon != name.size())
            continue;
        return std::sscanf(t.c_str() + colon + 1, "%ux%u", w, h) == 2;
    }
    return false;
}

/* The HUD map's widest size on the renderer's backend. */
unsigned hud_max_pct(const std::string &backend)
{
    return backend == "id8" ? kId8HudMaxPct : kHudMaxPct;
}

/* Top reserved height for the HUD map ONLY (0..240 px on 800x480 ID7 HUD,
 * scaled proportionally on 480x240 F-series). Guidance bar and other HUD
 * overlays are NOT restricted by this upper map limit. */
uint32_t hud_map_top_limit(uint32_t tw, uint32_t th, const std::string &backend, unsigned ceil_px)
{
    if (backend == "id8" || ceil_px == 0)
        return 0;
    const unsigned clamped = ceil_px > 240 ? 240 : ceil_px;
    uint32_t reserve = 0;
    if (tw >= 640 && th >= 400)
        reserve = clamped;
    else if (tw == kFSeriesHudWidth && th == kFSeriesHudHeight)
        reserve = (uint32_t)((uint64_t)clamped * th / 480);
    else
        return 0;
    const uint32_t max_reserve = th * 2 / 3;
    return reserve > max_reserve ? max_reserve : reserve;
}

/* Bottom reserved height for the HUD map ONLY (0..200 px on 800x480 ID7 HUD,
 * scaled proportionally on 480x240 F-series) so the below-map vector lane
 * guidance arrows sit cleanly underneath without map overlap. */
uint32_t hud_map_bottom_limit(uint32_t tw, uint32_t th, const std::string &backend, unsigned floor_px)
{
    if (backend == "id8" || floor_px == 0)
        return th;
    const unsigned clamped = floor_px > 200 ? 200 : floor_px;
    uint32_t reserve = 0;
    if (tw >= 640 && th >= 400)
        reserve = clamped;
    else if (tw == kFSeriesHudWidth && th == kFSeriesHudHeight)
        reserve = (uint32_t)((uint64_t)clamped * th / 480);
    else
        return th;
    const uint32_t max_reserve = th / 2;
    if (reserve > max_reserve)
        reserve = max_reserve;
    return th - reserve;
}

/* Why always_packed does not apply to a layer (MapFeed::unpacked_why_). */
const char *const kOddSize = "its size is not a multiple of 4";
const char *const kNotTaken = "the cluster renderer does not take it";

}  // namespace

MapFeed::MapFeed(const FeedConfig &cfg)
    : cfg_(cfg), tex_w_(cfg.video.w), tex_h_(cfg.video.h), client_("waze-on-cluster", cfg.socket), placed_x_(cfg.hud_offset_x), placed_y_(cfg.hud_offset_y)
{
    client_.on_ready = [this] {
        connected_ = true;
        /* The layer is made again on this connection, so only a refusal on it
         * counts, and no status request is outstanding on it. */
        refused_.clear();
        status_asked_ = false;
        held_new_ = held_new_ || held_pic_;   /* the client keeps no such frame for the layer it makes again */
        target_states_.clear();   /* each target's comes again on this connection */
        log_info("render: connected to the cluster renderer (%s; %s)", client_.backend.c_str(), client_.targets.c_str());
        /* the target's size in this hello other than the one the layer was
         * made for (cluster-render's HUD found to be the F Series one) */
        uint32_t tw = 0, th = 0;
        const bool resized = layer_ && target_size(client_.targets, cfg_.target, &tw, &th) &&
                             (tw != made_w_ || th != made_h_);
        if (resized)
            log_info("render: %s is %ux%u now (was %ux%u): the map's layer made again for it", cfg_.target.c_str(),
                     tw, th, made_w_, made_h_);
        if (!layer_) {
            make_layer();
        } else if (resized ||
                   (cfg_.always_packed && unpacked_why_ != kOddSize &&
                    (unpacked_why_ == nullptr) != client_.takes_always_packed()) ||
                   layer_fresh_ != client_.takes_fresh_ms()) {
            /* a cluster-render that takes always_packed or fresh_ms now, or
             * no longer: the layer made again for it, its next write whole */
            remake_layer();
        }
    };
    client_.on_layer = [this](uint32_t ref, const std::string &state, const std::string &reason) {
        if (ref != layer_)
            return;
        if (state != layer_state_ || reason != layer_reason_)
            log_info("render: map %s%s%s", state.c_str(), reason.empty() ? "" : " - ", reason.c_str());
        const bool changed = state != layer_state_;
        layer_state_ = state;
        layer_reason_ = reason;
        if (changed)
            sync_card();   /* the card follows the video's state */
    };
    client_.on_target = [this](const std::string &t, const std::string &state, const std::string &holder,
                               const std::string &) {
        target_states_[t] = state;
        if (t != drawn_target())
            return;
        holder_ = holder;
    };
    client_.on_host = [this](const cr::Host &h) {
        if (h.target == cfg_.target)
            set_host(h);
    };
    client_.on_budget = [this](unsigned cap, unsigned max, const std::string &reason) {
        cap_kb_ = cap;
        max_kb_ = max;
        budget_reason_ = reason;
    };
    client_.on_error = [this](const std::string &op, uint32_t ref, const std::string &reason) {
        if (card_layer_ && ref == card_layer_) {
            /* the map stays as it is without its card */
            log_warn("render: turn card: %s refused: %s", op.c_str(), reason.c_str());
            client_.drop(card_layer_);
            card_layer_ = 0;
            card_refused_ = true;
            return;
        }
        if (hud_arrow_layer_ && ref == hud_arrow_layer_) {
            log_warn("render: HUD arrow: %s refused: %s", op.c_str(), reason.c_str());
            client_.drop(hud_arrow_layer_);
            hud_arrow_layer_ = 0;
            hud_arrow_refused_ = true;
            return;
        }
        if (hud_road_layer_ && ref == hud_road_layer_) {
            log_warn("render: HUD road: %s refused: %s", op.c_str(), reason.c_str());
            client_.drop(hud_road_layer_);
            hud_road_layer_ = 0;
            hud_road_refused_ = true;
            return;
        }
        if (hud_eta_layer_ && ref == hud_eta_layer_) {
            log_warn("render: HUD ETA block: %s refused: %s", op.c_str(), reason.c_str());
            client_.drop(hud_eta_layer_);
            hud_eta_layer_ = 0;
            hud_eta_refused_ = true;
            return;
        }
        if (hud_speed_arrow_layer_ && ref == hud_speed_arrow_layer_) {
            log_warn("render: HUD speed-right arrow: %s refused: %s", op.c_str(), reason.c_str());
            client_.drop(hud_speed_arrow_layer_);
            hud_speed_arrow_layer_ = 0;
            hud_speed_arrow_refused_ = true;
            return;
        }
        log_error("render: %s refused: %s", op.c_str(), reason.c_str());
        if (op == "pictures")
            failure_ = reason;
        if (op == "layer") {
            refused_ = reason;
            /* the hosted layer refused: on the feed's own target (poll) */
            if (hosted() && ref == layer_) {
                host_unusable_ = true;
                remake_ = true;
            }
        }
    };
    client_.on_status = [this](const std::string &text) {
        report_ = text;
        status_asked_ = false;
    };
}

void MapFeed::make_layer()
{
    part_ = OutputPart();
    uint32_t tw = 0, th = 0;
    if (!target_size(client_.targets, cfg_.target, &tw, &th)) {
        refused_ = "the cluster renderer has no target " + cfg_.target;
        log_error("render: %s", refused_.c_str());
        return;
    }
    made_w_ = tw;
    made_h_ = th;
    show_due_ = false;
    refused_.clear();
    layer_state_ = "stalled";
    layer_reason_.clear();
    holder_.clear();
    /* Hidden by its host: no layer anywhere, nothing sent. */
    if (hosted() && !host_.shown)
        return;
    /* The map area: all of the map slot's scene, the centred 1088x480 of a
     * whole-panel one, a fitted centre on the HUD. */
    crk::QuadRect q = quad(tw, th);
    if (cfg_.rect.set() && cfg_.rect.fits(tw, th))
        q = crk::QuadRect{cfg_.rect.x, cfg_.rect.y, cfg_.rect.w, cfg_.rect.h};
    else if (cfg_.rect.set())
        log_warn("render: map_rect %u,%u,%u,%u is outside %s (%ux%u); the map area instead", cfg_.rect.x,
                 cfg_.rect.y, cfg_.rect.w, cfg_.rect.h, cfg_.target.c_str(), tw, th);
    /* The HUD, shown smaller than the decoded frame: the frame is scaled to
     * the size it is shown at (a multiple of 4 wide and high, as the
     * renderer and packed motion need), drawn 1:1 centred where the quad
     * was. On the cluster the KOMBI scales a map_rect itself. */
    cr::VideoOptions vo = cfg_.video;
    scaling_ = false;
    const uint32_t sw = q.w & ~3u, sh = q.h & ~3u;
    const bool hosted_layout = hosted() && layout();
    if (hosted_layout) {
        /* A layout's picture, hosted: all of it in the host's rect */
        q = crk::QuadRect{0, 0, host_.w, host_.h};
    } else if (hosted()) {
        /* Hosted: the part of the picture the host's src covers where the
         * map would be (q), where that part lands in the host's rect,
         * scaled on the head unit to at most that size. */
        MapRect crop, place;
        if (!host_crop(MapRect{q.x, q.y, q.w, q.h}, cfg_.video.w, cfg_.video.h,
                       MapRect{(uint32_t)host_.src_x, (uint32_t)host_.src_y, host_.src_w, host_.src_h},
                       MapRect{(uint32_t)host_.x, (uint32_t)host_.y, host_.w, host_.h}, &crop, &place)) {
            fall_back("the host's part of " + cfg_.target + " misses the map");
            return;
        }
        const uint32_t dw = (crop.w < place.w ? crop.w : place.w) & ~3u, dh = (crop.h < place.h ? crop.h : place.h) & ~1u;
        if (dw < 64 || dh < 32) {
            fall_back("the map's part in the host's rect is smaller than 64x32");
            return;
        }
        q = crk::QuadRect{place.x, place.y, place.w, place.h};
        vo.w = dw;
        vo.h = dh;
        scaling_ = true;
        shape_ = ScaleShape();
        shape_.w = cfg_.video.w;
        shape_.h = cfg_.video.h;
        shape_.dw = dw;
        shape_.dh = dh;
        shape_.crop_x = crop.x;
        shape_.crop_y = crop.y;
        shape_.crop_w = crop.w;
        shape_.crop_h = crop.h;
        if (cfg_.vpp_scale)
            part_ = OutputPart{crop.x, crop.y, crop.w, crop.h, dw, dh};
        log_info("render: hosted on %s: the map's %ux%u at %u,%u, as %ux%u%s", host_.into.c_str(), crop.w,
                 crop.h, crop.x, crop.y, dw, dh, part_.set() ? ", made by VPP (hosted_vpp_scale)" : "");
    } else if (cfg_.target == "hud" && cfg_.scale_down && hud_scales(sw, sh)) {
        /* a layout's part for the HUD: at most its size */
        const MapRect src = shown_part();
        uint32_t dw = sw, dh = sh;
        if (dw > src.w || dh > src.h) {
            dw = src.w & ~3u;
            dh = (uint32_t)((uint64_t)dw * sh / sw) & ~3u;
        }
        q.x += (q.w - dw) / 2;
        q.y += (q.h - dh) / 2;
        q.w = dw;
        q.h = dh;
        vo.w = dw;
        vo.h = dh;
        scaling_ = true;
        shape_ = ScaleShape();
        shape_.w = cfg_.video.w;
        shape_.h = cfg_.video.h;
        shape_.dw = dw;
        shape_.dh = dh;
        if (src.w != cfg_.video.w || src.h != cfg_.video.h) {
            shape_.crop_x = src.x;
            shape_.crop_y = src.y;
            shape_.crop_w = src.w;
            shape_.crop_h = src.h;
        }
        shape_.radius = cfg_.hud_round_corners ? (dh / 12 > 6 ? dh / 12 : 6) : 0;
        shape_.black = cfg_.hud_black_background;
        shape_.filter = cfg_.hud_filter;
    }
    /* a VPP-made picture is of no use to a layer of another part, or none */
    if (held_part_.set() && held_part_ != part_) {
        drop_held();
    }
    if (cfg_.always_packed) {
        /* the size first: only the renderer's answer changes on a reconnect */
        const char *why = vo.w % 4 || vo.h % 4 ? kOddSize : !client_.takes_always_packed() ? kNotTaken : nullptr;
        if (why && why != unpacked_why_)
            log_warn("render: always_packed: the map's %ux%u not packed, %s: its updates as pan_blocks decides", vo.w,
                     vo.h, why);
        unpacked_why_ = why;
        vo.always_packed = !why;
        vo.pan_blocks = vo.pan_blocks || vo.always_packed;
    }
    vo.fresh_ms = client_.takes_fresh_ms() ? kFreshMs : 0;
    layer_fresh_ = vo.fresh_ms != 0;
    lo_ = cr::LayerOptions();
    lo_.target = drawn_target();
    lo_.klass = "content";
    /* the map takes the slot back from the stock map; in a host's scene
     * the scene's owner decides that */
    lo_.contend = !hosted();
    lo_.guide_hold = cfg_.guide_hold;
    lo_.yield = hosted() || cfg_.target != "hud" || !cfg_.hud_keep_shown;
    /* marked as the hosted map, so a theme hosting it from its layers draws
     * it under them (an older renderer ignores the field) */
    lo_.hosted = hosted() ? cfg_.target : std::string();
    lo_.x = hosted_layout ? host_.x : (int)q.x;
    lo_.y = hosted_layout ? host_.y : (int)q.y;
    lo_.w = q.w;
    lo_.h = q.h;
    lo_.visible = live_ && !frozen_ && picture_ == Picture::Shown && (cfg_.target != "hud" || hud_map_allowed_);
    layer_ = client_.video(lo_, vo);
    if (hosted())
        target_size(client_.targets, host_.into, &tw, &th);
    log_info("render: map layer on %s (%ux%u), quad %ux%u at %d,%d%s%s", lo_.target.c_str(), tw, th, q.w, q.h, lo_.x, lo_.y,
             part_.set() ? ", the part made to it by VPP on the GPU"
             : scaling_  ? ", the frame scaled to it on the head unit"
                         : "",
             vo.always_packed ? ", every update packed (always_packed)" : "");
    sync_card();
    sync_hud_card();
}

void MapFeed::set_card(const std::vector<uint8_t> *rgba, unsigned w, unsigned h, int x, int y,
                       unsigned size_pct, bool bottom_anchor)
{
    card_refused_ = false;
    if (!rgba || !w || !h || rgba->size() != (size_t)w * h * 4) {
        card_px_.clear();
        card_w_ = card_h_ = 0;
        sync_card();
        return;
    }
    const bool same_shape = w == card_w_ && h == card_h_ && card_px_.size() == rgba->size();
    if (card_layer_ && same_shape) {
        /* the rows and columns that differ, as one rectangle */
        unsigned x0 = w, y0 = h, x1 = 0, y1 = 0;
        for (unsigned yy = 0; yy < h; yy++) {
            const uint8_t *a = &card_px_[(size_t)yy * w * 4], *b = &(*rgba)[(size_t)yy * w * 4];
            if (!std::memcmp(a, b, (size_t)w * 4))
                continue;
            unsigned l = 0, r = w - 1;
            while (!std::memcmp(a + l * 4, b + l * 4, 4))
                l++;
            while (std::memcmp(a + r * 4, b + r * 4, 4) == 0)
                r--;
            x0 = l < x0 ? l : x0;
            x1 = r > x1 ? r : x1;
            y0 = yy < y0 ? yy : y0;
            y1 = yy;
        }
        if (x0 <= x1) {
            const cr::FrameRect fr = {(uint16_t)x0, (uint16_t)y0, (uint16_t)(x1 - x0 + 1), (uint16_t)(y1 - y0 + 1)};
            std::vector<uint8_t> part((size_t)fr.w * fr.h * 4);
            for (unsigned yy = 0; yy < fr.h; yy++)
                std::memcpy(&part[(size_t)yy * fr.w * 4], &(*rgba)[((size_t)(y0 + yy) * w + x0) * 4], (size_t)fr.w * 4);
            client_.pixels(card_layer_, {fr}, part.data(), part.size());
        }
    } else if (card_layer_) {
        client_.drop(card_layer_);
        card_layer_ = 0;
    }
    card_px_ = *rgba;
    card_w_ = w;
    card_h_ = h;
    card_x_ = x;
    card_y_ = y;
    card_size_pct_ = size_pct;
    card_bottom_anchor_ = bottom_anchor;
    sync_card();
}

void MapFeed::sync_card()
{
    /* only over a map shown at its picture's size on a cluster target of
     * the feed's own (the card's place is in the picture's pixels), or at
     * the place its host gives the card, and only while that map is shown
     * and its video live: not before its first frame, stalled or refused.
     * Otherwise no layer at all. */
    const bool live = lo_.visible && layer_state_ != "stalled" && layer_state_ != "error" && layer_state_ != "hidden";
    const bool placed = hosted() ? host_.card_w && (host_.card_bottom || !card_bottom_anchor_) &&
                                       layer_state_ != "waiting"
                                 : !scaling_ && !layout() && lo_.w == cfg_.video.w && lo_.h == cfg_.video.h;
    const bool want = !card_px_.empty() && !card_refused_ && layer_ && live && placed && cfg_.target != "hud";
    if (!want || (card_layer_ && card_lo_.target != lo_.target)) {
        if (card_layer_)
            client_.drop(card_layer_);
        card_layer_ = 0;
        if (!want)
            return;
    }
    /* The card never asks for the slot, holds it, holds BMW's turn box
     * hidden or keeps the target over the HMI's pop-ups: the video alone
     * decides (the renderer ORs contend and ANDs guide_hold and yield over
     * a target's layers). At the top it lies where the cluster draws the
     * car's badge, which it has hidden. */
    cr::LayerOptions lo;
    lo.target = lo_.target;
    lo.klass = lo_.klass;
    lo.z = lo_.z + 1;
    lo.contend = false;
    lo.guide_hold = true;
    lo.hide_badge = !card_bottom_anchor_;
    lo.yield = true;
    lo.x = lo_.x + card_x_;
    lo.y = lo_.y + card_y_;
    lo.w = card_w_;
    lo.h = card_h_;
    // Keep the horizontal centre and the edge nearest the cluster frame fixed.
    lo.sx = lo.sy = card_size_pct_ / 100.0f;
    lo.pivot = true;
    lo.px = card_w_ / 2.0f;
    lo.py = card_bottom_anchor_ ? card_h_ : 0;
    lo.hosted = lo_.hosted;
    if (hosted()) {
        /* at most as wide as the host's place, and inside its rect */
        const int half = (card_w_ + 1) / 2;
        lo.sx = lo.sy = std::min({lo.sx, host_.card_w / (2.0f * half), host_.h / (float)card_h_});
        const int tall = std::min((int)std::ceil(card_h_ * lo.sy), (int)host_.h);
        lo.x = host_.card_x - half;
        lo.px = half;
        lo.y = card_bottom_anchor_ ? std::max(host_.card_bottom, host_.y + tall) - (int)card_h_
                                   : std::min(host_.card_top, host_.y + (int)host_.h - tall);
    }
    if (!card_layer_) {
        cr::ImageOptions io;
        io.w = card_w_;
        io.h = card_h_;
        io.fps = 5;
        io.bilinear = true;   /* scaled by the owner's size */
        card_layer_ = client_.image(lo, io);
        if (!card_layer_) {
            card_refused_ = true;
            return;
        }
        client_.pixels(card_layer_, {}, card_px_.data(), card_px_.size());
        card_lo_ = lo;
        log_info("render: turn card on %s, %ux%u at %d,%d", lo.target.c_str(), lo.w, lo.h, lo.x, lo.y);
        return;
    }
    if (lo.x != card_lo_.x || lo.y != card_lo_.y || lo.sx != card_lo_.sx || lo.py != card_lo_.py) {
        card_lo_ = lo;
        client_.set(card_layer_, lo);
    }
}

static void upload_dirty_rgba(cr::Client *client, uint32_t layer, const std::vector<uint8_t> &prev,
                              const std::vector<uint8_t> &next, unsigned w, unsigned h)
{
    unsigned x0 = w, y0 = h, x1 = 0, y1 = 0;
    for (unsigned yy = 0; yy < h; yy++) {
        const uint8_t *a = &prev[(size_t)yy * w * 4], *b = &next[(size_t)yy * w * 4];
        if (!std::memcmp(a, b, (size_t)w * 4))
            continue;
        unsigned l = 0, r = w - 1;
        while (!std::memcmp(a + l * 4, b + l * 4, 4))
            l++;
        while (std::memcmp(a + r * 4, b + r * 4, 4) == 0)
            r--;
        x0 = l < x0 ? l : x0;
        x1 = r > x1 ? r : x1;
        y0 = yy < y0 ? yy : y0;
        y1 = yy;
    }
    if (x0 <= x1) {
        const cr::FrameRect fr = {(uint16_t)x0, (uint16_t)y0, (uint16_t)(x1 - x0 + 1), (uint16_t)(y1 - y0 + 1)};
        std::vector<uint8_t> part((size_t)fr.w * fr.h * 4);
        for (unsigned yy = 0; yy < fr.h; yy++)
            std::memcpy(&part[(size_t)yy * fr.w * 4], &next[((size_t)(y0 + yy) * w + x0) * 4], (size_t)fr.w * 4);
        client->pixels(layer, {fr}, part.data(), part.size());
    }
}

void MapFeed::set_hud_arrow(const std::vector<uint8_t> *rgba, unsigned w, unsigned h)
{
    hud_arrow_refused_ = false;
    if (!rgba || !w || !h || rgba->size() != (size_t)w * h * 4) {
        hud_arrow_px_.clear();
        hud_arrow_w_ = hud_arrow_h_ = 0;
        sync_hud_card();
        return;
    }
    const bool same_shape = w == hud_arrow_w_ && h == hud_arrow_h_ && hud_arrow_px_.size() == rgba->size();
    if (hud_arrow_layer_ && same_shape) {
        upload_dirty_rgba(&client_, hud_arrow_layer_, hud_arrow_px_, *rgba, w, h);
    } else if (hud_arrow_layer_) {
        client_.drop(hud_arrow_layer_);
        hud_arrow_layer_ = 0;
    }
    hud_arrow_px_ = *rgba;
    hud_arrow_w_ = w;
    hud_arrow_h_ = h;
    sync_hud_card();
}

void MapFeed::set_hud_road(const std::vector<uint8_t> *rgba, unsigned w, unsigned h)
{
    hud_road_refused_ = false;
    if (!rgba || !w || !h || rgba->size() != (size_t)w * h * 4) {
        hud_road_px_.clear();
        hud_road_w_ = hud_road_h_ = 0;
        sync_hud_card();
        return;
    }
    const bool same_shape = w == hud_road_w_ && h == hud_road_h_ && hud_road_px_.size() == rgba->size();
    if (hud_road_layer_ && same_shape) {
        upload_dirty_rgba(&client_, hud_road_layer_, hud_road_px_, *rgba, w, h);
    } else if (hud_road_layer_) {
        client_.drop(hud_road_layer_);
        hud_road_layer_ = 0;
    }
    hud_road_px_ = *rgba;
    hud_road_w_ = w;
    hud_road_h_ = h;
    sync_hud_card();
}

void MapFeed::set_hud_eta(const std::vector<uint8_t> *rgba, unsigned w, unsigned h)
{
    hud_eta_refused_ = false;
    if (!rgba || !w || !h || rgba->size() != (size_t)w * h * 4) {
        hud_eta_px_.clear();
        hud_eta_w_ = hud_eta_h_ = 0;
        sync_hud_card();
        return;
    }
    const bool same_shape = w == hud_eta_w_ && h == hud_eta_h_ && hud_eta_px_.size() == rgba->size();
    if (hud_eta_layer_ && same_shape) {
        upload_dirty_rgba(&client_, hud_eta_layer_, hud_eta_px_, *rgba, w, h);
    } else if (hud_eta_layer_) {
        client_.drop(hud_eta_layer_);
        hud_eta_layer_ = 0;
    }
    hud_eta_px_ = *rgba;
    hud_eta_w_ = w;
    hud_eta_h_ = h;
    sync_hud_card();
}

void MapFeed::set_hud_speed_arrow(const std::vector<uint8_t> *rgba, unsigned w, unsigned h)
{
    hud_speed_arrow_refused_ = false;
    if (!rgba || !w || !h || rgba->size() != (size_t)w * h * 4) {
        hud_speed_arrow_px_.clear();
        hud_speed_arrow_w_ = hud_speed_arrow_h_ = 0;
        sync_hud_card();
        return;
    }
    const bool same_shape = w == hud_speed_arrow_w_ && h == hud_speed_arrow_h_ && hud_speed_arrow_px_.size() == rgba->size();
    if (hud_speed_arrow_layer_ && same_shape) {
        upload_dirty_rgba(&client_, hud_speed_arrow_layer_, hud_speed_arrow_px_, *rgba, w, h);
    } else if (hud_speed_arrow_layer_) {
        client_.drop(hud_speed_arrow_layer_);
        hud_speed_arrow_layer_ = 0;
    }
    hud_speed_arrow_px_ = *rgba;
    hud_speed_arrow_w_ = w;
    hud_speed_arrow_h_ = h;
    sync_hud_card();
}

void MapFeed::set_hud_speed_arrow_size(unsigned pct)
{
    if (pct < 60) pct = 60;
    if (pct > 160) pct = 160;
    if (cfg_.hud_speed_arrow_size == pct)
        return;
    cfg_.hud_speed_arrow_size = pct;
    sync_hud_card();
}

void MapFeed::set_hud_speed_arrow_offset(int dx, int dy)
{
    cfg_.hud_speed_arrow_x = dx;
    cfg_.hud_speed_arrow_y = dy;
    sync_hud_card();
}

void MapFeed::set_hud_lanes_anchor(unsigned anchor)
{
    cfg_.hud_lanes_anchor = anchor ? 1u : 0u;
    sync_hud_card();
}

void MapFeed::set_hud_card_layout(int dx, int dy, bool swap,
                                  unsigned arrow_size, int arrow_x, int arrow_y,
                                  unsigned road_size, int road_x, int road_y,
                                  unsigned eta_size, int eta_x, int eta_y)
{
    cfg_.hud_card_x = dx;
    cfg_.hud_card_y = dy;
    cfg_.hud_card_swap = swap;
    cfg_.hud_arrow_size = arrow_size;
    cfg_.hud_arrow_x = arrow_x;
    cfg_.hud_arrow_y = arrow_y;
    cfg_.hud_road_size = road_size;
    cfg_.hud_road_x = road_x;
    cfg_.hud_road_y = road_y;
    cfg_.hud_eta_size = eta_size;
    cfg_.hud_eta_x = eta_x;
    cfg_.hud_eta_y = eta_y;
    sync_hud_card();
}

void MapFeed::sync_hud_card()
{
    uint32_t tw = 0, th = 0;
    const bool have_target = cfg_.target == "hud" && client_.connected() &&
                             target_size(client_.targets, "hud", &tw, &th) && !disabled();
    const bool want_arrow = have_target && !hud_arrow_px_.empty() && !hud_arrow_refused_;
    const bool want_road = have_target && !hud_road_px_.empty() && !hud_road_refused_;
    const bool want_eta = have_target && !hud_eta_px_.empty() && !hud_eta_refused_;
    const bool want_speed_arrow = have_target && !hud_speed_arrow_px_.empty() && !hud_speed_arrow_refused_;
    if (!want_arrow && hud_arrow_layer_) {
        client_.drop(hud_arrow_layer_);
        hud_arrow_layer_ = 0;
    }
    if (!want_road && hud_road_layer_) {
        client_.drop(hud_road_layer_);
        hud_road_layer_ = 0;
    }
    if (!want_eta && hud_eta_layer_) {
        client_.drop(hud_eta_layer_);
        hud_eta_layer_ = 0;
    }
    if (!want_speed_arrow && hud_speed_arrow_layer_) {
        client_.drop(hud_speed_arrow_layer_);
        hud_speed_arrow_layer_ = 0;
    }
    if (!want_arrow && !want_road && !want_eta && !want_speed_arrow)
        return;

    /* Fixed compact center-anchored slots (76 + 6 + 196 + 6 + 156 = 440 px) so
     * scaling any single element scales around its own center and NEVER pushes
     * neighbouring blocks outward toward the HUD edges. */
    const int bar_cx = (int)tw / 2 + cfg_.hud_card_x;
    const int bar_cy = (th >= 400 ? 128 : 42) + cfg_.hud_card_y;

    const uint32_t reserved_floor = hud_map_bottom_limit(tw, th, client_.backend, cfg_.hud_floor_y);
    auto sync_centered = [&](uint32_t *layer, cr::LayerOptions *last_lo, bool *refused,
                             const std::vector<uint8_t> &px, unsigned w, unsigned h,
                             int cx, int cy, float sc, int z_off, const char *label, int y_limit) {
        const int half_sw = (int)std::lround(w * sc * 0.5f);
        const int half_sh = (int)std::lround(h * sc * 0.5f);
        const int min_cx = half_sw, max_cx = std::max(half_sw, (int)tw - half_sw);
        const int min_cy = half_sh, max_cy = std::max(half_sh, y_limit - half_sh);
        cx = cx < min_cx ? min_cx : cx > max_cx ? max_cx : cx;
        cy = cy < min_cy ? min_cy : cy > max_cy ? max_cy : cy;
        cr::LayerOptions lo;
        lo.target = "hud";
        lo.klass = "overlay";
        lo.z = lo_.z + z_off;
        lo.contend = false;
        lo.guide_hold = true;
        lo.yield = !cfg_.hud_keep_shown;
        lo.visible = true;
        lo.x = cx - (int)(w / 2);
        lo.y = cy - (int)(h / 2);
        lo.w = w;
        lo.h = h;
        lo.sx = lo.sy = sc;
        lo.pivot = true;
        lo.px = w * 0.5f;
        lo.py = h * 0.5f;
        if (!*layer) {
            cr::ImageOptions io;
            io.w = w;
            io.h = h;
            io.fps = 5;
            io.bilinear = true;
            *layer = client_.image(lo, io);
            if (!*layer) {
                *refused = true;
                return;
            }
            client_.pixels(*layer, {}, px.data(), px.size());
            *last_lo = lo;
            log_info("render: %s %ux%u centre %d,%d (scale %.0f%%)", label, lo.w, lo.h, cx, cy, sc * 100.0f);
            return;
        }
        if (lo.x != last_lo->x || lo.y != last_lo->y || lo.sx != last_lo->sx || lo.yield != last_lo->yield) {
            *last_lo = lo;
            client_.set(*layer, lo);
        }
    };

    const float sc_arrow = std::max(0.75f, std::min(2.00f, cfg_.hud_arrow_size / 100.0f));
    const float sc_road = std::max(0.75f, std::min(1.50f, cfg_.hud_road_size / 100.0f));
    const float sc_eta = std::max(0.75f, std::min(1.50f, cfg_.hud_eta_size / 100.0f));

    const int arrow_cx = bar_cx + (cfg_.hud_card_swap ? -20 : -182) + cfg_.hud_arrow_x;
    const int arrow_cy = bar_cy + cfg_.hud_arrow_y;
    const int road_cx = bar_cx + (cfg_.hud_card_swap ? 122 : -40) + cfg_.hud_road_x;
    const int road_cy = bar_cy + cfg_.hud_road_y;
    const int eta_cx = bar_cx + (cfg_.hud_card_swap ? -142 : 142) + cfg_.hud_eta_x;
    const int eta_cy = bar_cy + cfg_.hud_eta_y;

    if (want_arrow)
        sync_centered(&hud_arrow_layer_, &hud_arrow_lo_, &hud_arrow_refused_, hud_arrow_px_, hud_arrow_w_, hud_arrow_h_,
                      arrow_cx, arrow_cy, sc_arrow, 2, "HUD arrow", (int)th);
    if (want_road)
        sync_centered(&hud_road_layer_, &hud_road_lo_, &hud_road_refused_, hud_road_px_, hud_road_w_, hud_road_h_,
                      road_cx, road_cy, sc_road, 3, "HUD road", (int)th);
    if (want_eta)
        sync_centered(&hud_eta_layer_, &hud_eta_lo_, &hud_eta_refused_, hud_eta_px_, hud_eta_w_, hud_eta_h_,
                      eta_cx, eta_cy, sc_eta, 4, "HUD ETA", (int)th);
    if (want_speed_arrow) {
        /* Vector lane guidance row: anchor 0 = bottom-right below HUD map
         * (clear of left stock speed & 5AU); anchor 1 = top-left directly under
         * the main guidance arrow + road block. Fine-tune offsets apply on top
         * of either anchor. */
        const float sc_ln = std::max(0.60f, std::min(1.60f, (float)cfg_.hud_speed_arrow_size / 100.0f));
        int base_cx = 0, base_cy = 0;
        if (cfg_.hud_lanes_anchor == 1) {
            const float aw_eff = hud_arrow_w_ ? (float)hud_arrow_w_ : 76.0f;
            const float ah_eff = hud_arrow_h_ ? (float)hud_arrow_h_ : 76.0f;
            const float rh_eff = hud_road_h_ ? (float)hud_road_h_ : 64.0f;
            const int left_x = arrow_cx - (int)std::lround(aw_eff * sc_arrow * 0.5f);
            const int bot_y = std::max(arrow_cy + (int)std::lround(ah_eff * sc_arrow * 0.5f),
                                       road_cy + (int)std::lround(rh_eff * sc_road * 0.5f));
            base_cx = left_x + (int)std::lround(hud_speed_arrow_w_ * sc_ln * 0.5f) + 4;
            base_cy = bot_y + (int)std::lround(hud_speed_arrow_h_ * sc_ln * 0.5f) + 2;
        } else {
            /* On BMW G38 ID7 800x480 HUD, the physical windshield optical
             * mirror cuts off around y=390..400 (bottom of ETA sits near y=390).
             * Place bottom-right lanes at cy=356 (y=330..382), directly below
             * the HUD map bottom (~323) and aligned with ETA (~358), well
             * inside the visible optical window and clear of left 5AU/speed. */
            base_cx = (int)tw / 2 + (tw >= 640 ? 56 : 40);
            base_cy = (th >= 400) ? ((int)th - 124) : (int)std::lround((float)th * 0.74f);
        }
        const int ln_cx = base_cx + cfg_.hud_speed_arrow_x;
        const int ln_cy = base_cy + cfg_.hud_speed_arrow_y;
        sync_centered(&hud_speed_arrow_layer_, &hud_speed_arrow_lo_, &hud_speed_arrow_refused_,
                      hud_speed_arrow_px_, hud_speed_arrow_w_, hud_speed_arrow_h_,
                      ln_cx, ln_cy, sc_ln, 5, "HUD lane row", (int)th);
    }
}

void MapFeed::fall_back(const std::string &why)
{
    log_warn("render: %s: the map on %s instead, until the host changes", why.c_str(), cfg_.target.c_str());
    host_unusable_ = true;
    make_layer();
}

void MapFeed::set_host(const cr::Host &h)
{
    if (h == host_)
        return;
    cr::Host map = h;   /* the host's, but for the card's place */
    map.card_x = host_.card_x;
    map.card_top = host_.card_top;
    map.card_bottom = host_.card_bottom;
    map.card_w = host_.card_w;
    const bool card_only = map == host_;
    host_ = h;
    if (card_only) {
        sync_card();   /* the map stays as it is */
        return;
    }
    host_unusable_ = remake_ = card_refused_ = false;
    part_ = OutputPart();   /* the next layer's, if any */
    if (!hosted())
        log_info("render: %s is not hosted any more: the map on its own target", cfg_.target.c_str());
    else
        log_info("render: %s hosted on %s at %ux%u+%d+%d%s", cfg_.target.c_str(), h.into.c_str(), h.w, h.h,
                 h.x, h.y, h.shown ? "" : ", hidden there: nothing sent");
    remake_layer();
}

MapRect MapFeed::shown_part_uncropped() const
{
    MapRect base{0, 0, cfg_.video.w, cfg_.video.h};
    if (cfg_.target == "hud" && hud_part_.set() && hud_part_.x + hud_part_.w <= cfg_.video.w &&
        hud_part_.y + hud_part_.h <= cfg_.video.h)
        base = MapRect{hud_part_.x, hud_part_.y, hud_part_.w, hud_part_.h};
    if (cfg_.target == "hud" && cfg_.hud_zoom && base.w >= 160 && base.h >= 96) {
        const uint32_t zp = std::max<uint32_t>(110, std::min<uint32_t>(220, cfg_.hud_zoom_pct));
        const uint32_t cw = std::max<uint32_t>(128, (base.w * 100 / zp) & ~3u);
        const uint32_t ch = std::max<uint32_t>(64, (base.h * 100 / zp) & ~3u);
        const uint32_t cx = (base.x + (base.w - cw) / 2) & ~1u;
        const uint32_t cy = (base.y + (base.h - ch) * 35 / 100) & ~1u;
        return MapRect{cx, cy, cw, ch};
    }
    return base;
}

MapRect MapFeed::shown_part() const
{
    MapRect base = shown_part_uncropped();
    if (cfg_.target == "hud" && (cfg_.hud_crop_left > 0 || cfg_.hud_crop_right > 0) && base.w >= 192) {
        uint32_t pl = std::min<uint32_t>(45, cfg_.hud_crop_left);
        uint32_t pr = std::min<uint32_t>(45, cfg_.hud_crop_right);
        if (pl + pr > 65)
            pr = 65 - pl;
        const uint32_t cut_l = (base.w * pl / 100) & ~1u;
        const uint32_t cut_r = (base.w * pr / 100) & ~1u;
        const uint32_t nw = (base.w - cut_l - cut_r) & ~3u;
        if (nw >= 128 && base.x + cut_l + nw <= cfg_.video.w)
            return MapRect{base.x + cut_l, base.y, nw, base.h};
    }
    return base;
}

void MapFeed::set_frame_size(uint32_t w, uint32_t h, const HudPart &hud)
{
    const HudPart part = cfg_.target == "hud" ? hud : HudPart();
    if (w == cfg_.video.w && h == cfg_.video.h) {
        if (part != hud_part_) {
            hud_part_ = part;
            log_info("render: the HUD shows the layout's %ux%u at %u,%u", part.w, part.h, part.x, part.y);
            remake_layer();
        }
        return;
    }
    hud_part_ = part;
    log_info("render: the map's frames %ux%u (%s): its layer made again for them", w, h,
             w == tex_w_ && h == tex_h_ ? "the map's own" : "a layout's");
    cfg_.video.w = w;
    cfg_.video.h = h;
    /* nothing of the size before goes to the new layer */
    drop_held();
    if (layer_) {
        client_.drop(layer_);
        layer_ = 0;
    }
    if (client_.connected())
        make_layer();
}

void MapFeed::remake_layer()
{
    if (layer_) {
        keep_newest();
        client_.drop(layer_);
        layer_ = 0;
    }
    if (client_.connected())
        make_layer();
}

/* The HUD's quad of sw x sh (multiples of 4) takes the frame scaled: the
 * whole frame when it is smaller than it, or always a layout's part. */
bool MapFeed::hud_scales(uint32_t sw, uint32_t sh) const
{
    if (sw < 64 || sh < 32)
        return false;
    if (shown_part().w != cfg_.video.w || shown_part().h != cfg_.video.h)
        return true;
    return (sw < cfg_.video.w || sh < cfg_.video.h) && sw <= cfg_.video.w && sh <= cfg_.video.h;
}

/* Where the map goes on a target of tw x th: the kit's fitted rect, or on
 * the HUD with a size set (or the F Series HUD's 480x240), that width (the
 * picture's shape kept, at most the HUD's height), centred; on the HUD then
 * moved by the offset, held inside the scene. */
crk::QuadRect MapFeed::quad(uint32_t tw, uint32_t th) const
{
    if (cfg_.target != "hud" || !cfg_.video.w || !cfg_.video.h)
        return crk::map_quad(tw, th, cfg_.video.w, cfg_.video.h);
    /* the shape of what the HUD shows: uncropped base first so left oncoming-lane
     * crop trims cleanly from the left edge without shifting or stretching own lanes */
    const MapRect full_src = shown_part_uncropped();
    const MapRect src = shown_part();
    crk::QuadRect q;
    /* iDrive 8's HUD scene is the HUD's map box itself: a default of its
     * own, not the kit's fitted box */
    const bool f_series = tw == kFSeriesHudWidth && th == kFSeriesHudHeight;
    const unsigned max = hud_max_pct(client_.backend);
    const unsigned pct = cfg_.hud_width_pct ? cfg_.hud_width_pct
                         : client_.backend == "id8" ? kId8HudStandardPct
                         : f_series ? kHudStandardPct : 0;
    uint32_t map_top = hud_map_top_limit(tw, th, client_.backend, cfg_.hud_ceil_y);
    uint32_t map_bottom = hud_map_bottom_limit(tw, th, client_.backend, cfg_.hud_floor_y);
    const uint32_t min_band = (th >= 400 ? 120u : 64u);
    if (map_top + min_band > map_bottom) {
        if (map_bottom >= min_band) {
            map_top = map_bottom - min_band;
        } else {
            map_top = 0;
            map_bottom = std::min(th, min_band);
        }
    }
    const uint32_t band_h = map_bottom - map_top;
    if (!pct) {
        q = crk::map_quad(tw, th, full_src.w, full_src.h);
        if (q.h > band_h) {
            q.h = band_h;
            q.w = (uint32_t)((q.h * (uint64_t)full_src.w + full_src.h / 2) / full_src.h);
            q.x = (tw - q.w) / 2;
        }
        if (q.y < map_top)
            q.y = map_top;
        if (q.y + q.h > map_bottom)
            q.y = map_bottom - q.h;
    } else {
        uint64_t w = (uint64_t)tw * (pct > max ? max : pct) / 100;
        uint64_t h = (w * full_src.h + full_src.w / 2) / full_src.w;
        if (h > band_h) {
            h = band_h;
            w = (h * full_src.w + full_src.h / 2) / full_src.h;
        }
        uint32_t base_y = (uint32_t)((th - h) / 2);
        if (base_y < map_top)
            base_y = map_top;
        if (base_y + h > map_bottom)
            base_y = (uint32_t)(map_bottom - h);
        q = crk::QuadRect{(uint32_t)((tw - w) / 2), base_y, (uint32_t)w, (uint32_t)h};
    }
    if (src.w < full_src.w && full_src.w > 0) {
        const uint32_t cut_l_src = src.x > full_src.x ? (src.x - full_src.x) : 0;
        const uint32_t dx_l = (uint32_t)((uint64_t)q.w * cut_l_src / full_src.w);
        const uint32_t nw = std::max<uint32_t>(64, (uint32_t)((uint64_t)q.w * src.w / full_src.w) & ~3u);
        q.x += dx_l;
        q.w = nw;
    }
    const long x = (long)q.x + cfg_.hud_offset_x, y = (long)q.y + cfg_.hud_offset_y;
    const long xmax = (long)tw - (long)q.w;
    const long ymin = (long)map_top, ymax = (long)map_bottom - (long)q.h;
    const uint32_t cx = q.x, cy = q.y;
    q.x = (uint32_t)(x < 0 ? 0 : x > xmax ? xmax : x);
    q.y = (uint32_t)(y < ymin ? ymin : y > ymax ? ymax : y);
    placed_x_ = (int)q.x - (int)cx;
    placed_y_ = (int)q.y - (int)cy;
    room_x_ = (int)cx;
    room_y_ = (int)std::max<long>((long)cy - ymin, ymax - (long)cy);
    return q;
}

void MapFeed::set_hud_offset(int dx, int dy)
{
    if (dx == cfg_.hud_offset_x && dy == cfg_.hud_offset_y)
        return;
    cfg_.hud_offset_x = placed_x_ = dx;
    cfg_.hud_offset_y = placed_y_ = dy;
    uint32_t tw, th;
    /* hosted, the host places it: the offset waits for the HUD's own */
    if (cfg_.target != "hud" || !layer_ || hosted() || !target_size(client_.targets, "hud", &tw, &th))
        return;
    const crk::QuadRect q = quad(tw, th);
    cfg_.hud_offset_x = placed_x_;
    cfg_.hud_offset_y = placed_y_;
    lo_.x = (int)q.x;
    lo_.y = (int)q.y;
    client_.set(layer_, lo_);
    log_info("render: HUD map moved to %u,%u (offset %+d,%+d)", q.x, q.y, placed_x_, placed_y_);
}

void MapFeed::set_hud_keep_shown(bool keep)
{
    cfg_.hud_keep_shown = keep;
    const bool yield = hosted() || cfg_.target != "hud" || !keep;
    if (layer_ && lo_.yield != yield) {
        lo_.yield = yield;
        client_.set(layer_, lo_);
        log_info("render: HUD map %s", keep ? "kept shown over BMW's pop-ups" : "gives way to BMW's pop-ups");
    }
    sync_hud_card();
}

void MapFeed::set_hud_filter(const HudFilter &f)
{
    if (cfg_.hud_filter == f)
        return;
    cfg_.hud_filter = f;
    if (cfg_.target != "hud")
        return;
    shape_.filter = f;
    if (scaling_) {
        held_new_ = true;
        next_send_ms_ = 0;
        if (held_.empty())
            elsewhere_ = true;
    }
    log_info("render: HUD filter mode=%d fade=%d cut=%d detail=%d green=%d warm=%d gain=%d top=%d left=%d right=%d",
             f.enabled, f.fade, f.cut, f.detail, f.green, f.warm, f.gain, f.top, f.left, f.right);
}

void MapFeed::set_hud_zoom(bool on)
{
    if (cfg_.hud_zoom == on)
        return;
    cfg_.hud_zoom = on;
    if (cfg_.target != "hud" || !layer_ || hosted())
        return;
    log_info("render: HUD junction zoom %s (%u%%)", on ? "on" : "off", cfg_.hud_zoom_pct);
    remake_layer();
}

void MapFeed::set_hud_zoom_pct(unsigned pct)
{
    if (pct < 110) pct = 110;
    if (pct > 220) pct = 220;
    if (cfg_.hud_zoom_pct == pct)
        return;
    cfg_.hud_zoom_pct = pct;
    if (cfg_.target != "hud" || !cfg_.hud_zoom || !layer_ || hosted())
        return;
    log_info("render: HUD junction zoom ratio %u%%", pct);
    remake_layer();
}

void MapFeed::set_hud_crop_left(unsigned pct)
{
    if (pct > 45) pct = 45;
    if (cfg_.hud_crop_left == pct)
        return;
    cfg_.hud_crop_left = pct;
    if (cfg_.target != "hud" || !layer_ || hosted())
        return;
    log_info("render: HUD left crop %u%%", pct);
    remake_layer();
}

void MapFeed::set_hud_crop_right(unsigned pct)
{
    if (pct > 45) pct = 45;
    if (cfg_.hud_crop_right == pct)
        return;
    cfg_.hud_crop_right = pct;
    if (cfg_.target != "hud" || !layer_ || hosted())
        return;
    log_info("render: HUD right crop %u%%", pct);
    remake_layer();
}

void MapFeed::set_hud_ceil_y(unsigned px)
{
    if (px > 240) px = 240;
    if (cfg_.hud_ceil_y == px)
        return;
    cfg_.hud_ceil_y = px;
    uint32_t tw = 0, th = 0;
    if (cfg_.target != "hud" || !layer_ || hosted() || !target_size(client_.targets, "hud", &tw, &th))
        return;
    const crk::QuadRect q = quad(tw, th);
    cfg_.hud_offset_x = placed_x_;
    cfg_.hud_offset_y = placed_y_;
    log_info("render: HUD top reserve %u px (map y=%u..%u)", px, q.y, q.y + q.h);
    if (q.w != lo_.w || q.h != lo_.h) {
        remake_layer();
    } else {
        lo_.x = (int)q.x;
        lo_.y = (int)q.y;
        client_.set(layer_, lo_);
    }
}

void MapFeed::set_hud_floor_y(unsigned px)
{
    if (px > 200) px = 200;
    if (cfg_.hud_floor_y == px)
        return;
    cfg_.hud_floor_y = px;
    uint32_t tw = 0, th = 0;
    if (cfg_.target == "hud" && layer_ && !hosted() && target_size(client_.targets, "hud", &tw, &th)) {
        const crk::QuadRect q = quad(tw, th);
        cfg_.hud_offset_x = placed_x_;
        cfg_.hud_offset_y = placed_y_;
        log_info("render: HUD bottom reserve %u px (map y=%u..%u)", px, q.y, q.y + q.h);
        if (q.w != lo_.w || q.h != lo_.h) {
            remake_layer();
        } else {
            lo_.x = (int)q.x;
            lo_.y = (int)q.y;
            client_.set(layer_, lo_);
        }
    }
    sync_hud_card();
}

void MapFeed::set_fps(unsigned fps)
{
    if (fps < 5) fps = 5;
    if (fps > 30) fps = 30;
    if (cfg_.video.fps == fps)
        return;
    cfg_.video.fps = fps;
    next_send_ms_ = 0;
    if (!layer_)
        return;
    log_info("render: %s frame rate cap %u fps", cfg_.target.c_str(), fps);
    remake_layer();
}

void MapFeed::set_hud_map_allowed(bool on)
{
    if (hud_map_allowed_ == on)
        return;
    hud_map_allowed_ = on;
    sync_video_visibility();
}

void MapFeed::set_hud_width(unsigned pct)
{
    if (pct == cfg_.hud_width_pct)
        return;
    cfg_.hud_width_pct = pct;
    uint32_t tw, th;
    /* hosted, the host sizes it: the width waits for the HUD's own */
    if (cfg_.target != "hud" || !layer_ || hosted() || !target_size(client_.targets, "hud", &tw, &th))
        return;
    /* the texture's size changes with it: a new layer at the new size */
    log_info("render: HUD map %u%% wide", pct);
    remake_layer();
}

void MapFeed::set_guide_hold(bool hold)
{
    cfg_.guide_hold = hold;
    if (layer_ && lo_.guide_hold != hold) {
        lo_.guide_hold = hold;
        client_.set(layer_, lo_);
    }
}

void MapFeed::poll(int64_t now_ms, short revents)
{
    if (client_.fd() < 0 || (revents & (POLLIN | POLLOUT | POLLHUP | POLLERR)))
        client_.poll(now_ms);
    client_.sweep();
    if (remake_) {
        remake_ = false;
        log_warn("render: the hosted layer refused: the map on %s instead, until the host changes", cfg_.target.c_str());
        remake_layer();
    }
    follow_seen(now_ms);
    follow_await(now_ms);
    keep_layer(now_ms);
    send_pending(now_ms);
    if (connected_ && !client_.connected()) {
        connected_ = false;
        card_layer_ = 0;
        hud_arrow_layer_ = 0;
        hud_road_layer_ = 0;
        hud_eta_layer_ = 0;
        hud_speed_arrow_layer_ = 0;
        log_warn("render: the cluster renderer went away; reconnecting");
        /* Its hosts went with it: the layer comes back on the feed's own
         * target, and in the host's scene again once it says so. */
        set_host(cr::Host());
    }
    if (client_.connected()) {
        down_since_ms_ = -1;
    } else if (down_since_ms_ < 0) {
        down_since_ms_ = now_ms;
    } else if (!down_long_ && now_ms - down_since_ms_ >= kUnreachableMs) {
        down_long_ = true;
    }
    if (client_.connected() && down_long_) {
        down_long_ = false;
    }
    show_when_sent();
    sync_card();
    sync_hud_card();
    count_second(now_ms);
}

void MapFeed::count_second(int64_t now_ms)
{
    if (now_ms - second_ms_ < 1000)
        return;
    const int rate = second_ms_ ? (int)((int64_t)frames_ * 1000 / (now_ms - second_ms_)) : 0;
    rate_ = rate;
    frames_ = 0;
    second_ms_ = now_ms;
}

bool MapFeed::sending() const
{
    return layer_ && client_.connected() && (lo_.visible || show_due_);
}

/* Counted as the frames the client would send, whether or not they go. */
void MapFeed::offer(std::vector<uint8_t> *atlas, uint64_t id, int64_t now_ms)
{
    if (layer_ && client_.connected()) {
        frames_++;
        offered_++;
    }
    if (scaling_ || !sending() || unseen() || !client_.frame(layer_, atlas, id)) {
        hold(atlas, id);
    } else {
        id_ = id;
        held_new_ = elsewhere_ = in_worker_ = false;
        held_pic_.reset();
    }
    send_pending(now_ms);
    count_second(now_ms);
}

void MapFeed::offer_part(std::vector<uint8_t> *atlas, uint64_t id, const OutputPart &part, int64_t now_ms)
{
    if (!part_.set() || part != part_)
        return;   /* made for a part the layer no longer shows */
    if (layer_ && client_.connected()) {
        frames_++;
        offered_++;
    }
    hold(atlas, id);
    held_part_ = part;
    send_pending(now_ms);
    count_second(now_ms);
}

bool MapFeed::wants_pictures() const
{
    return layer_ && client_.takes_pictures() && lo_.visible && (!scaling_ || part_.set());
}

bool MapFeed::pictures(const std::shared_ptr<const cr::PictureSet> &set)
{
    return set && wants_pictures() && client_.pictures(layer_, set) == cr::Client::PicturesState::Taken;
}

void MapFeed::offer_picture(const std::shared_ptr<const cr::Picture> &picture, uint64_t id, const OutputPart &part,
                            int64_t now_ms)
{
    if (part != part_ || (scaling_ && !part_.set()))
        return;   /* made for a part the layer no longer shows, or for none */
    if (layer_ && client_.connected()) {
        frames_++;
        offered_++;
    }
    drop_held();
    id_ = id;
    held_pic_ = picture;
    held_part_ = part;
    held_new_ = true;
    if (sending() && !unseen() && !awaiting(now_ms) && worker_.idle())
        held_new_ = !send_held();
    count_second(now_ms);
}

bool MapFeed::send_held()
{
    return held_pic_ ? client_.picture(layer_, held_pic_, id_) : client_.frame(layer_, &held_, id_);
}

void MapFeed::drop_held()
{
    held_.clear();
    held_pic_.reset();
    held_part_ = OutputPart();
    held_new_ = elsewhere_ = in_worker_ = false;
}

void MapFeed::repeat(uint64_t id, int64_t now_ms)
{
    id_ = id;
    if (layer_ && client_.connected()) {
        frames_++;
        offered_++;
    }
    if (sending() && !unseen())
        send_newest();
    count_second(now_ms);
}

void MapFeed::send_newest()
{
    if (!held_new_)
        client_.repeat(layer_, id_);
    else if (!elsewhere_ && (!scaling_ || (held_part_.set() && worker_.idle())))
        held_new_ = !send_held();
}

void MapFeed::send_pending(int64_t now_ms)
{
    uint64_t sid = 0;
    if (worker_.take(&scaled_, &sid, shape_, in_worker_ ? &held_ : nullptr)) {
        in_worker_ = false;
        if (unseen())
            held_new_ = !held_.empty();   /* scaled again when seen */
        else if (!scaled_.empty() && layer_)
            client_.frame(layer_, &scaled_, sid);
    }
    /* a VPP-made picture goes as it is, after the worker's */
    if (held_part_.set() || held_pic_) {
        if (held_new_ && sending() && worker_.idle() && !unseen() && !awaiting(now_ms))
            held_new_ = !send_held();
        return;
    }
    if (!scaling_ || !held_new_ || elsewhere_ || in_worker_ || !sending() || now_ms < next_send_ms_ ||
        !worker_.idle() || unseen() || awaiting(now_ms))
        return;
    if (worker_.submit(&held_, id_, shape_)) {
        held_new_ = false;
        in_worker_ = true;
        unsigned fps = cfg_.video.fps;
        if (fps_cap() && (!fps || fps_cap() < fps))
            fps = fps_cap();
        if (!fps) {
            next_send_ms_ = 0;
        } else {
            const int64_t step = 1000 / (int64_t)fps;
            if (next_send_ms_ <= 0 || now_ms - next_send_ms_ >= step)
                next_send_ms_ = now_ms + step;
            else
                next_send_ms_ += step;
        }
    }
}

void MapFeed::hold(std::vector<uint8_t> *atlas, uint64_t id)
{
    id_ = id;
    held_pic_.reset();
    held_.swap(*atlas);
    held_new_ = true;
    elsewhere_ = in_worker_ = false;
    held_part_ = OutputPart();
}

void MapFeed::changed(uint64_t id)
{
    id_ = id;
    held_pic_.reset();
    held_new_ = elsewhere_ = true;
    in_worker_ = false;
}

bool MapFeed::wants_picture(int64_t now_ms) const
{
    return elsewhere_ && held_new_ && sending() && now_ms >= next_send_ms_ && worker_.idle() && !unseen() &&
           !awaiting(now_ms);
}

bool MapFeed::latest(std::vector<uint8_t> *out) const
{
    if (elsewhere_ || in_worker_ || held_part_.set() || held_pic_)
        return false;
    if (scaling_ ? held_.empty() : !held_new_)
        return layer_ && !scaling_ && client_.latest(layer_, out);
    *out = held_;
    return true;
}

bool MapFeed::disabled() const
{
    auto d = client_.disabled.find(cfg_.target);
    return client_.connected() && d != client_.disabled.end() && d->second;
}

bool MapFeed::unseen() const
{
    if (hosted() && !host_.shown)
        return true;
    /* The target in a state in which the renderer writes nothing of it; and
     * only for a layer made with fresh_ms, without which the renderer would
     * write a frame from before first when the map is seen again. */
    if (!layer_ || !client_.connected() || !lo_.visible || layer_state_ != "waiting" || !layer_fresh_)
        return false;
    const auto t = target_states_.find(drawn_target());
    return t != target_states_.end() && (t->second == "parked" || t->second == "waiting" || t->second == "unavailable");
}

void MapFeed::follow_seen(int64_t now_ms)
{
    const bool unseen = this->unseen();
    if (unseen == unseen_)
        return;
    unseen_ = unseen;
    log_info("render: the map on %s %s", drawn_target().c_str(),
             unseen ? "is not seen: no frames, the layer kept with repeats" : "is seen: its frames at their rate");
    if (unseen) {
        kept_ms_ = now_ms;
        await_until_ms_ = -1;
        return;
    }
    next_send_ms_ = 0;   /* a layer that scales: the newest picture to the worker now */
    /* The producer's newest picture on its way goes first: the one at hand
     * waits for it, kAwaitMs at most (fresh_ms holds the renderer's older
     * frame meanwhile). */
    if (picture_coming_) {
        await_id_ = id_;
        await_until_ms_ = now_ms + kAwaitMs;
        return;
    }
    send_at_hand();
}

void MapFeed::send_at_hand()
{
    if (!sending())
        return;
    std::vector<uint8_t> copy;
    if (held_new_ || held_pic_)
        held_new_ = held_pic_ ? !send_held() : (send_newest(), held_new_);
    else if (client_.latest(layer_, &copy))
        client_.frame(layer_, &copy, id_);
}

bool MapFeed::awaiting(int64_t now_ms) const
{
    return await_until_ms_ >= 0 && id_ == await_id_ && now_ms < await_until_ms_;
}

void MapFeed::follow_await(int64_t now_ms)
{
    if (await_until_ms_ < 0)
        return;
    if (id_ != await_id_) {
        await_until_ms_ = -1;
    } else if (now_ms >= await_until_ms_) {
        await_until_ms_ = -1;
        send_at_hand();
    }
}

int64_t MapFeed::keep_every_ms() const
{
    const int64_t quarter = (int64_t)cfg_.video.stall_ms / 4;
    return quarter > 0 && quarter < kUnseenMs ? quarter : kUnseenMs;
}

void MapFeed::keep_layer(int64_t now_ms)
{
    if (!unseen_ || !layer_ || !client_.connected() || !lo_.visible || now_ms - kept_ms_ < keep_every_ms())
        return;
    client_.repeat(layer_, id_);
    kept_ms_ = now_ms;
}

int64_t MapFeed::wake_in_ms(int64_t now_ms) const
{
    if (scaling_ && layer_ && !worker_.idle())
        return worker_.done_fd() >= 0 ? -1 : kScaleWaitMs;
    if (unseen_ && layer_)
        return std::max<int64_t>(1, kept_ms_ + keep_every_ms() - now_ms);
    if (await_until_ms_ >= 0)
        return std::max<int64_t>(1, await_until_ms_ - now_ms);
    if (!scaling_ || !layer_)
        return -1;
    return held_new_ && sending() && !disabled() ? std::max<int64_t>(1, next_send_ms_ - now_ms) : -1;
}

void MapFeed::keep_newest()
{
    if (held_pic_) {
        held_new_ = true;
    } else if (held_part_.set()) {   /* the layer's last VPP-made picture, for a layer of its part */
        if (!held_new_)
            held_new_ = client_.latest(layer_, &held_);
    } else if (scaling_)
        held_new_ = true;
    else if (!held_new_)
        held_new_ = client_.latest(layer_, &held_);
}

void MapFeed::show_when_sent()
{
    if (!show_due_ || !layer_ || client_.frame_waiting(layer_) || (held_new_ && (scaling_ || elsewhere_)) ||
        in_worker_)
        return;
    show_due_ = false;
    lo_.visible = true;
    client_.set(layer_, lo_);
    sync_card();
}

void MapFeed::sync_video_visibility()
{
    const bool visible = live_ && !frozen_ && picture_ == Picture::Shown && (cfg_.target != "hud" || hud_map_allowed_);
    if (!layer_ || (lo_.visible || show_due_) == visible)
        return;
    show_due_ = visible;
    if (visible) {
        if (client_.connected())
            send_newest();
        show_when_sent();
    } else if (lo_.visible) {
        lo_.visible = false;
        client_.set(layer_, lo_);
        sync_card();
    }
}

void MapFeed::set_stream(bool live, bool frozen, Picture picture)
{
    if (live == live_ && frozen == frozen_ && picture == picture_)
        return;
    const char *line = !live                       ? "is not live"
                       : frozen                    ? "froze"
                       : picture == Picture::None  ? "is live, no frame yet"
                       : picture == Picture::Blank ? "is live, its picture blank"
                                                   : "is live, with a picture";
    if (line != stream_line_)   /* frames after the stream ends change only the verdicts */
        log_info("render: CarPlay's cluster stream %s", line);
    stream_line_ = line;
    live_ = live;
    frozen_ = frozen;
    picture_ = picture;
    sync_video_visibility();
}

void MapFeed::request_report()
{
    if (client_.connected() && !status_asked_) {
        client_.request_status();
        status_asked_ = true;
    }
}

bool StatusLog::due(const FeedStatus &s, int64_t now_ms)
{
    const std::string state = s.state + '\n' + s.target;
    if (logged_ && state == state_) {
        if (s.reason == reason_)
            return false;
        if (s.stream_reason || stream_) {
            if (now_ms - stream_ms_ < kStreamMs)
                return false;
            stream_ms_ = now_ms;
        }
    }
    state_ = state;
    reason_ = s.reason;
    stream_ = s.stream_reason;
    logged_ = true;
    return true;
}

FeedStatus MapFeed::status(const std::string &decode, const std::string &stream) const
{
    FeedStatus s;
    s.target = drawn_target();
    s.hosted = hosted();
    s.hud_width_pct = cfg_.hud_width_pct;
    s.hud_offset_x = placed_x_;
    s.hud_room_x = room_x_;
    s.hud_room_y = room_y_;
    s.hud_keep_shown = cfg_.hud_keep_shown;
    s.hud_offset_y = placed_y_;
    s.upload_cap_kb = cap_kb_;
    s.upload_reason = budget_reason_;
    s.guide_hold = cfg_.guide_hold;
    auto g = client_.guide_disabled.find(cfg_.target);
    s.guide_disabled = client_.connected() && g != client_.guide_disabled.end() && g->second;
    s.hud_max_pct = client_.connected() ? hud_max_pct(client_.backend) : 0;
    s.hud_standard_pct = client_.connected() && client_.backend == "id8" ? kId8HudStandardPct : 0;
    s.disabled = disabled();
    char cap[96] = "";
    if (cap_kb_ && cap_kb_ < max_kb_)
        std::snprintf(cap, sizeof cap, ", upload cap %u KB/s", cap_kb_);
    if (!refused_.empty()) {
        s.state = "error";
        s.reason = refused_;
    } else if (!client_.connected()) {
        s.state = down_long_ ? "error" : "starting";
        s.reason = down_long_ ? "cluster renderer not reachable" : "waiting for the cluster renderer";
    } else if (frozen_ && live_) {
        s.state = "frozen";
        s.reason = "the phone's cluster stream froze";
    } else if (!live_) {
        s.state = "idle";
    } else if (picture_ != Picture::Shown) {
        s.state = "idle";   /* the layer hidden: the stock map shows */
        s.reason = stream;
        s.stream_reason = !stream.empty();
        if (stream.empty() && picture_ == Picture::Blank)
            s.reason = kWaiting;
    } else if (hosted() && !host_.shown) {
        s.state = "idle";   /* no layer: nothing sent */
        s.reason = kHostHidden;
    } else if (layer_state_ == "shown") {
        s.state = "showing";
        char p[400];
        std::snprintf(p, sizeof p, "map — %d frames/s (%s%s)", rate_, decode.c_str(), cap);
        s.page = p;
        s.reason = stream;
        s.stream_reason = !stream.empty();
    } else if (layer_state_ == "waiting" || layer_state_ == "suspended") {
        s.state = "starting";
        if (layer_state_ == "suspended")
            s.reason = "under an alert on the cluster";
        else if (holder_ == "stock")
            s.reason = "the stock map holds the slot";
        else if (holder_ == "foreign")
            s.reason = "another app holds the slot";
        else
            s.reason = layer_reason_;
    } else if (layer_state_ == "error") {
        s.state = "error";
        s.reason = layer_reason_;
    } else {
        s.state = "idle";   /* stalled: no frames yet, or none for idle_ms */
        s.reason = stream;
        s.stream_reason = !stream.empty();
    }
    if (s.page.empty())
        s.page = decode;
    return s;
}

}  // namespace woc
