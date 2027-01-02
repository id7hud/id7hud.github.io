// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Robert Nisipeanu
/* waze-on-cluster: decode the captured CarPlay 2nd-screen H.264 (the Waze/Maps
 * cluster map) and hand it to the shared cluster renderer (cluster-render),
 * which draws it in a cluster slot. The service runs from boot, so it decodes
 * from the stream's first keyframe; the map goes up with the first non-blank
 * picture and comes down when the stream ends, freezes or stays blank
 * (map_feed.h, freeze_watch.h). On the cluster the map goes on its map slot
 * (map_feeds.h). The control socket reports its status and log to the app.
 *
 *   waze-on-cluster [-c FILE] [-s key=value]...     serve the control socket
 *   waze-on-cluster [-c FILE] bench-pack I420_FILE  time the packed-motion packing
 *
 * The settings are the shipped configuration's (-c), any -s, the app's saved
 * ones (state_file, map_state_file) and the opt-in ones (features_file).
 *
 * The H.264 reaches this tool through the sink the carplay patch points at
 * (patch/carplay_patch.js --sink/--capture), after the patch advertises the 2nd
 * display and makes CarPlay self-start the stream (PATCH.md Edits 1 and 3). It
 * receives on the media bus (avb_stream, the AVB capture mode), a local UDP
 * socket (udp_port) and the FIFO. README.md.
 *
 * On iDrive 8 the cluster draws CarPlay's map itself; the service shows the
 * map on the HUD alone, from the same stream (id8_hud.h). */
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <vector>

#include "alt_screen.h"
#include "card_choice.h"
#include "config.h"
#include "control.h"
#include "opt_in.h"
#include "picture_share.h"
#include "guide_setting.h"
#include "cluster_nav_view.h"
#include "guidance_link.h"
#include "turn_card_setting.h"
#include "head_unit.h"
#include "id8_hud.h"
#include "keyframe_ask.h"
#include "keys.h"
#include "layout_state.h"
#include "log.h"
#include "block_pack.h"
#include "map_feed.h"
#include "map_feeds.h"
#include "cid_vision_client.h"
#include "map_geometry.h"
#include "map_state.h"
#include "refused.h"
#include "video_producer.h"
#include "yuv_atlas.h"

using namespace cld;
using namespace woc;
using crk::atlas_height;
using crk::block_bytes;
using crk::pack_blocks;
using crk::texture_size_error;

/* component.json's version, given by the target build. */
#ifndef WOC_VERSION
#define WOC_VERSION ""
#endif

namespace {

/* The local conf earlier versions read, kept on the unit for a downgrade.
 * This version does not read it. */
const char kUnreadLocalConf[] = "/var/opt/waze-on-cluster/waze-on-cluster.local.conf";

/* turn_card_blocked: why the turn card gets no manoeuvres
 * (cluster_nav_view.h), "" when nothing keeps them away. */
std::string status_line(const FeedStatus &s, const TurnCardSetting &card, const char *turn_card_blocked)
{
    return "{\"ev\":\"status\",\"state\":" + json_escape(s.state) + ",\"target\":" + json_escape(s.target) +
           ",\"page\":" + json_escape(s.page) + ",\"reason\":" + json_escape(s.reason) +
           ",\"upload_cap_kb_per_s\":" + std::to_string(s.upload_cap_kb) +
           ",\"upload_reason\":" + json_escape(s.upload_reason) +
           ",\"hide_bmw_guidance\":" + (s.guide_hold ? "1" : "0") +
           ",\"guide_disabled\":" + (s.guide_disabled ? "1" : "0") +
           ",\"cluster\":" + (s.cluster ? "1" : "0") +
           ",\"hud\":" + (s.hud ? "1" : "0") +
           ",\"hud_nav_only\":" + (s.hud_nav_only ? "1" : "0") + ",\"hud_state\":" + json_escape(s.hud_state) +
           ",\"hud_fps\":" + std::to_string(s.hud_fps) +
           ",\"hud_width_pct\":" + std::to_string(s.hud_width_pct) +
           (s.hud_standard_pct ? ",\"hud_standard_pct\":" + std::to_string(s.hud_standard_pct) : std::string()) +
           (s.hud_max_pct ? ",\"hud_max_pct\":" + std::to_string(s.hud_max_pct) : std::string()) +
           ",\"hud_x\":" + std::to_string(s.hud_offset_x) + ",\"hud_y\":" + std::to_string(s.hud_offset_y) +
           (s.hud_room_x >= 0 ? ",\"hud_room_x\":" + std::to_string(s.hud_room_x) + ",\"hud_room_y\":" + std::to_string(s.hud_room_y)
                              : std::string()) +
           ",\"hud_keep_shown\":" + (s.hud_keep_shown ? "1" : "0") +
           ",\"hud_map_mode\":" + std::to_string(s.hud_map_mode) +
           ",\"hud_trigger_m\":" + std::to_string(s.hud_trigger_m) +
           ",\"hud_zoom\":" + (s.hud_zoom ? "1" : "0") +
           ",\"hud_zoom_pct\":" + std::to_string(s.hud_zoom_pct) +
           ",\"hud_crop_left\":" + std::to_string(s.hud_crop_left) +
           ",\"hud_crop_right\":" + std::to_string(s.hud_crop_right) +
           ",\"hud_ceil_y\":" + std::to_string(s.hud_ceil_y) +
           ",\"hud_floor_y\":" + std::to_string(s.hud_floor_y) +
           ",\"hud_card\":" + (s.hud_card ? "1" : "0") +
           ",\"hud_show_arrow\":" + (s.hud_show_arrow ? "1" : "0") +
           ",\"hud_show_road\":" + (s.hud_show_road ? "1" : "0") +
           ",\"hud_show_eta\":" + (s.hud_show_eta ? "1" : "0") +
           ",\"hud_show_lanes\":" + (s.hud_show_lanes ? "1" : "0") +
           ",\"hud_lanes_anchor\":" + std::to_string(s.hud_lanes_anchor) +
           ",\"hud_lanes_style\":" + std::to_string(s.hud_lanes_style) +
           ",\"hud_card_plate\":" + (s.hud_card_plate ? "1" : "0") +
           ",\"hud_card_size\":" + std::to_string(s.hud_card_size) +
           ",\"hud_card_x\":" + std::to_string(s.hud_card_x) +
           ",\"hud_card_y\":" + std::to_string(s.hud_card_y) +
           ",\"hud_card_swap\":" + (s.hud_card_swap ? "1" : "0") +
           ",\"hud_arrow_size\":" + std::to_string(s.hud_arrow_size) +
           ",\"hud_arrow_x\":" + std::to_string(s.hud_arrow_x) +
           ",\"hud_arrow_y\":" + std::to_string(s.hud_arrow_y) +
           ",\"hud_road_size\":" + std::to_string(s.hud_road_size) +
           ",\"hud_road_x\":" + std::to_string(s.hud_road_x) +
           ",\"hud_road_y\":" + std::to_string(s.hud_road_y) +
           ",\"hud_eta_size\":" + std::to_string(s.hud_eta_size) +
           ",\"hud_eta_x\":" + std::to_string(s.hud_eta_x) +
           ",\"hud_eta_y\":" + std::to_string(s.hud_eta_y) +
           ",\"hud_arrow_col\":" + std::to_string(s.hud_arrow_col) +
           ",\"hud_text_col\":" + std::to_string(s.hud_text_col) +
           ",\"hud_speed_arrow\":" + (s.hud_speed_arrow ? "1" : "0") +
           ",\"hud_speed_arrow_size\":" + std::to_string(s.hud_speed_arrow_size) +
           ",\"hud_speed_arrow_x\":" + std::to_string(s.hud_speed_arrow_x) +
           ",\"hud_speed_arrow_y\":" + std::to_string(s.hud_speed_arrow_y) +
           ",\"turn_card_alpha\":" + std::to_string(s.turn_card_alpha) +
           ",\"turn_card_arrow_col\":" + std::to_string(s.turn_card_arrow_col) +
           ",\"turn_card_text_col\":" + std::to_string(s.turn_card_text_col) +
           ",\"turn_card_top_x\":" + std::to_string(s.turn_card_top_x) +
           ",\"turn_card_top_y\":" + std::to_string(s.turn_card_top_y) +
           ",\"turn_card_bot_x\":" + std::to_string(s.turn_card_bot_x) +
           ",\"turn_card_bot_y\":" + std::to_string(s.turn_card_bot_y) +
           ",\"hud_bg_mode\":" + std::to_string(s.hud_filter.enabled) +
           ",\"hud_bg_fade\":" + std::to_string(s.hud_filter.fade) +
           ",\"hud_bg_cut\":" + std::to_string(s.hud_filter.cut) +
           ",\"hud_bg_detail\":" + std::to_string(s.hud_filter.detail) +
           ",\"hud_bg_green\":" + std::to_string(s.hud_filter.green) +
           ",\"hud_bg_warm\":" + std::to_string(s.hud_filter.warm) +
           ",\"hud_bg_gain\":" + std::to_string(s.hud_filter.gain) +
           ",\"hud_bg_top\":" + std::to_string(s.hud_filter.top) +
           ",\"hud_bg_bottom\":" + std::to_string(s.hud_filter.bottom) +
           ",\"hud_bg_left\":" + std::to_string(s.hud_filter.left) +
           ",\"hud_bg_right\":" + std::to_string(s.hud_filter.right) +
           ",\"hud_popup_active\":" + (s.hud_popup_active ? "1" : "0") +
           ",\"hud_preview\":" + (s.hud_preview ? "1" : "0") +
           (s.state == "native" ? std::string() : ",\"turn_card\":" + json_escape(card.name()) +
            ",\"turn_card_size_pct\":" + std::to_string(card.size_pct())) +
           (card.offers_phone() ? (card.phone() ? ",\"carplay_card\":1" : ",\"carplay_card\":0") : "") +
           /* only while a cluster setting keeps the card's manoeuvres away */
           (*turn_card_blocked ? ",\"turn_card_blocked\":" + json_escape(turn_card_blocked) : std::string()) +
           /* only while BMW's own route keeps the map away */
           (s.bmw_route ? ",\"bmw_route\":1" : "") +
           /* only while hosted: otherwise the line is as it always was */
           (s.hosted ? ",\"hosted\":1" : "") + "}";
}

class Server : public Control::Handler {
public:
    Server(MapFeeds *feeds, GuideSetting *guide, TurnCardSetting *card, bool id8) : feeds_(feeds), guide_(guide), id8_(id8), card_(card) {}
    void set_control(Control *c) { control_ = c; }
    /* The layout a test asks for (the layout command; empty: none). */
    const std::string &test_layout() const { return test_layout_; }

    /* cluster and hud turn the map on each off or on ("on"), hud also sizes
     * and places the HUD's; the map itself comes and goes with the stream.
     * guide is the app's switch for BMW's turn box (guide_setting.h). */
    void on_command(const std::map<std::string, std::string> &msg) override
    {
        const std::string &cmd = msg.at("cmd");
        auto hide = msg.find("hide");
        auto pct = msg.find("hud_width_pct");
        auto hx = msg.find("hud_x"), hy = msg.find("hud_y"), on = msg.find("on");
        auto keep = msg.find("hud_keep_shown");
        if (id8_ && cmd != "hud" && cmd != "cluster" && cmd != "hud_extra" && cmd != "hud_preview") return;
        if (cmd == "guide" && hide != msg.end() && guide_->set(hide->second)) {
            log_info("guide: BMW's turn box %s while the map shows", guide_->hide() ? "hidden" : "shown");
            feeds_->set_guide_hold(guide_->hide());
        } else if (cmd == "turn_card" && msg.count("mode") && card_->set(msg.at("mode"))) {
            log_info("turn card: %s", msg.at("mode").c_str());
            feeds_->set_turn_card(card_->mode() != TurnCardSetting::Off, card_->mode() == TurnCardSetting::Top);
        } else if (cmd == "turn_card_size" && msg.count("pct") && card_->set_size(msg.at("pct"), now_ms())) {
            feeds_->set_turn_card_size(card_->size_pct());
        } else if (cmd == "hud_extra") {
            if (msg.count("rem_dist"))
                extra_rem_dist_ = msg.at("rem_dist");
            if (msg.count("rem_time"))
                extra_rem_time_ = msg.at("rem_time");
            if (msg.count("lanes"))
                extra_lanes_ = msg.at("lanes");
            show_maneuver();
        } else if (cmd == "hud_preview") {
            const bool want = msg.count("on") && msg.at("on") == "1";
            hud_preview_ = want;
            hud_preview_until_ms_ = want ? now_ms() + 20000 : 0;
            if (want) {
                Maneuver m;
                m.kind = Maneuver::UTurn;
                m.distance = msg.count("distance") ? msg.at("distance") : "113 m";
                m.distance_m = parse_distance_metres(m.distance);
                m.road = msg.count("road") ? msg.at("road") : "\xe8\xbf\x9b\xe5\x85\xa5 \xe9\x87\x91\xe8\xb0\xb7\xe5\x8c\x97\xe8\xb7\xaf";
                m.arrival = msg.count("arrival") ? msg.at("arrival") : "14:25";
                m.remaining = msg.count("remaining") ? msg.at("remaining") : "18 \xe5\x88\x86\xe9\x92\x9f";
                m.remaining_dist = msg.count("rem_dist") ? msg.at("rem_dist") : "12.6 km";
                m.lanes = msg.count("lanes") ? msg.at("lanes") : "S|U*|LU*";
                preview_maneuver_ = m;
            }
            feeds_->set_hud_preview(want, now_ms());
            show_maneuver();
        } else if (cmd == "maneuver" && msg.count("kind")) {
            /* a manoeuvre for the turn card, the app's example: shown over
             * the navigation's until kind none comes, or for
             * CardChoice::kExampleMs at most (card_choice.h) */
            Maneuver m;
            if (!maneuver_kind(msg.at("kind"), &m.kind)) {
                log_warn("maneuver: unknown kind %s", msg.at("kind").c_str());
            } else {
                if (msg.count("distance"))
                    m.distance = msg.at("distance");
                if (msg.count("road"))
                    m.road = msg.at("road");
                if (msg.count("arrival"))
                    m.arrival = msg.at("arrival");
                if (msg.count("remaining"))
                    m.remaining = msg.at("remaining");
                if (msg.count("rem_dist"))
                    m.remaining_dist = msg.at("rem_dist");
                if (msg.count("exit"))
                    m.exit_deg = (int)std::strtol(msg.at("exit").c_str(), nullptr, 10) % 360;
                choice_.set_example(m, now_ms(), msg.count("if_idle") && msg.at("if_idle") == "1");
                show_maneuver();
            }
        } else if (cmd == "layout") {
            /* a test's and diagnostics': the map's layout (layout_state.h)
             * over the host's, until the next layout command; an empty id
             * gives it back to the map's host */
            test_layout_ = msg.count("id") ? msg.at("id") : std::string();
            log_info("layouts: a test asks for %s", test_layout_.empty() ? "nothing" : test_layout_.c_str());
        } else if (cmd == "cluster" && on != msg.end() && (on->second == "0" || on->second == "1")) {
            if (!id8_)
                feeds_->set_cluster(on->second == "1");
            else if (on->second == "0")
                log_warn("cluster: iDrive 8's cluster draws the map itself; it stays on");
        } else if (cmd == "hud") {
            bool handled = false;
            auto get_long = [&](const char *k, long *out) -> bool {
                auto it = msg.find(k);
                if (it == msg.end()) return false;
                char *end = nullptr;
                const long v = std::strtol(it->second.c_str(), &end, 10);
                if (it->second.empty() || *end) return false;
                *out = v;
                return true;
            };
            if (on != msg.end()) {
                handled = true;
                if (on->second == "0" || on->second == "1")
                    feeds_->set_hud(on->second == "1");
                else
                    log_warn("hud: on must be 0 or 1, not %s", on->second.c_str());
            }
            if (pct != msg.end()) {
                handled = true;
                long v;
                if (parse_control_integer(pct->second, &v) && (v == 0 || (v >= 20 && v <= 100))) {
                    log_info("hud: map %ld%% wide", v);
                    feeds_->set_hud_width((unsigned)v);
                } else {
                    log_warn("hud: width %s out of range (0, or 20-100)", pct->second.c_str());
                }
            }
            /* and where it is: moved from the centre, in HUD pixels (-800..800 each; held inside the HUD) */
            if (hx != msg.end() || hy != msg.end()) {
                handled = true;
                long x = feeds_->hud_offset_x(), y = feeds_->hud_offset_y();
                if ((hx == msg.end() || parse_control_integer(hx->second, &x)) &&
                    (hy == msg.end() || parse_control_integer(hy->second, &y)) &&
                    x >= -800 && x <= 800 && y >= -800 && y <= 800) {
                    log_info("hud: map moved %+ld,%+ld from the centre", x, y);
                    feeds_->set_hud_offset((int)x, (int)y);
                } else {
                    log_warn("hud: offsets must be integers from -800 to 800");
                }
            }
            /* and whether it stays shown over BMW's pop-ups */
            if (!id8_ && keep != msg.end()) {
                handled = true;
                if (keep->second == "0" || keep->second == "1")
                    feeds_->set_hud_keep_shown(keep->second == "1");
                else
                    log_warn("hud: hud_keep_shown must be 0 or 1, not %s", keep->second.c_str());
            }
            long val = 0;
            if (get_long("hud_nav_only", &val) && (val == 0 || val == 1)) { handled = true; feeds_->set_hud_nav_only(val == 1); }
            if (get_long("hud_map_mode", &val) && val >= 0 && val <= 2) { handled = true; feeds_->set_hud_map_mode((int)val); }
            if (get_long("hud_trigger_m", &val) && val >= 50 && val <= 2000) { handled = true; feeds_->set_hud_trigger_m((int)val); }
            if (get_long("hud_zoom", &val) && (val == 0 || val == 1)) { handled = true; feeds_->set_hud_zoom(val == 1); }
            if (get_long("hud_zoom_pct", &val) && val >= 110 && val <= 220) { handled = true; feeds_->set_hud_zoom_pct((unsigned)val); }
            if (get_long("hud_crop_left", &val) && val >= 0 && val <= 45) { handled = true; feeds_->set_hud_crop_left((unsigned)val); }
            if (get_long("hud_crop_right", &val) && val >= 0 && val <= 45) { handled = true; feeds_->set_hud_crop_right((unsigned)val); }
            if (get_long("hud_ceil_y", &val) && val >= 0 && val <= 240) { handled = true; feeds_->set_hud_ceil_y((unsigned)val); }
            if (get_long("hud_floor_y", &val) && val >= 0 && val <= 200) { handled = true; feeds_->set_hud_floor_y((unsigned)val); }
            if (get_long("hud_fps", &val) && val >= 5 && val <= 30) { handled = true; feeds_->set_hud_fps((unsigned)val); }
            if (get_long("hud_card", &val) && (val == 0 || val == 1)) { handled = true; feeds_->set_hud_card(val == 1); }
            if (get_long("hud_show_arrow", &val) && (val == 0 || val == 1)) { handled = true; feeds_->set_hud_show_arrow(val == 1); }
            if (get_long("hud_show_road", &val) && (val == 0 || val == 1)) { handled = true; feeds_->set_hud_show_road(val == 1); }
            if (get_long("hud_show_eta", &val) && (val == 0 || val == 1)) { handled = true; feeds_->set_hud_show_eta(val == 1); }
            if (get_long("hud_show_lanes", &val) && (val == 0 || val == 1)) { handled = true; feeds_->set_hud_show_lanes(val == 1); }
            if (get_long("hud_lanes_anchor", &val) && (val == 0 || val == 1)) { handled = true; feeds_->set_hud_lanes_anchor((unsigned)val); }
            if (get_long("hud_lanes_style", &val) && (val == 0 || val == 1)) {
                handled = true;
                feeds_->set_hud_lanes_style((unsigned)val);
                log_info("hud: lane arrows style = %s", val ? "amap_raw" : "vector");
            }
            if (get_long("hud_card_plate", &val) && (val == 0 || val == 1)) { handled = true; feeds_->set_hud_card_plate(val == 1); }
            if (get_long("hud_card_size", &val) && val >= 75 && val <= 150) { handled = true; feeds_->set_hud_card_size((unsigned)val); }
            if (msg.count("hud_card_x") || msg.count("hud_card_y")) {
                long cx = feeds_->hud_card_x(), cy = feeds_->hud_card_y();
                get_long("hud_card_x", &cx);
                get_long("hud_card_y", &cy);
                if (cx >= -400 && cx <= 400 && cy >= -240 && cy <= 480) {
                    handled = true;
                    feeds_->set_hud_card_offset((int)cx, (int)cy);
                }
            }
            if (get_long("hud_card_swap", &val) && (val == 0 || val == 1)) {
                handled = true;
                feeds_->set_hud_card_swap(val == 1);
            }
            if (get_long("hud_arrow_size", &val) && val >= 75 && val <= 200) {
                handled = true;
                feeds_->set_hud_arrow_size((unsigned)val);
            }
            if (msg.count("hud_arrow_x") || msg.count("hud_arrow_y")) {
                long ax = feeds_->hud_arrow_x(), ay = feeds_->hud_arrow_y();
                get_long("hud_arrow_x", &ax);
                get_long("hud_arrow_y", &ay);
                if (ax >= -400 && ax <= 560 && ay >= -240 && ay <= 480) {
                    handled = true;
                    feeds_->set_hud_arrow_offset((int)ax, (int)ay);
                }
            }
            if (get_long("hud_road_size", &val) && val >= 75 && val <= 150) {
                handled = true;
                feeds_->set_hud_road_size((unsigned)val);
            }
            if (msg.count("hud_road_x") || msg.count("hud_road_y")) {
                long rx = feeds_->hud_road_x(), ry = feeds_->hud_road_y();
                get_long("hud_road_x", &rx);
                get_long("hud_road_y", &ry);
                if (rx >= -480 && rx <= 480 && ry >= -240 && ry <= 480) {
                    handled = true;
                    feeds_->set_hud_road_offset((int)rx, (int)ry);
                }
            }
            if (get_long("hud_eta_size", &val) && val >= 75 && val <= 150) {
                handled = true;
                feeds_->set_hud_eta_size((unsigned)val);
            }
            if (msg.count("hud_eta_x") || msg.count("hud_eta_y")) {
                long ex = feeds_->hud_eta_x(), ey = feeds_->hud_eta_y();
                get_long("hud_eta_x", &ex);
                get_long("hud_eta_y", &ey);
                if (ex >= -640 && ex <= 480 && ey >= -240 && ey <= 480) {
                    handled = true;
                    feeds_->set_hud_eta_offset((int)ex, (int)ey);
                }
            }
            if (get_long("hud_arrow_col", &val) && val >= 0 && val <= 5) {
                handled = true;
                feeds_->set_hud_arrow_col((unsigned)val);
            }
            if (get_long("hud_text_col", &val) && val >= 0 && val <= 5) {
                handled = true;
                feeds_->set_hud_text_col((unsigned)val);
            }
            if (get_long("hud_speed_arrow", &val) && (val == 0 || val == 1)) {
                handled = true;
                feeds_->set_hud_speed_arrow(val == 1);
            }
            if (get_long("hud_speed_arrow_size", &val) && val >= 60 && val <= 160) {
                handled = true;
                feeds_->set_hud_speed_arrow_size((unsigned)val);
            }
            if (msg.count("hud_speed_arrow_x") || msg.count("hud_speed_arrow_y")) {
                long sx = feeds_->hud_speed_arrow_x(), sy = feeds_->hud_speed_arrow_y();
                get_long("hud_speed_arrow_x", &sx);
                get_long("hud_speed_arrow_y", &sy);
                if (sx >= -400 && sx <= 400 && sy >= -420 && sy <= 420) {
                    handled = true;
                    feeds_->set_hud_speed_arrow_offset((int)sx, (int)sy);
                }
            }
            if (get_long("turn_card_alpha", &val) && val >= 0 && val <= 100) {
                handled = true;
                feeds_->set_turn_card_alpha((unsigned)val);
            }
            if (get_long("turn_card_arrow_col", &val) && val >= 0 && val <= 5) {
                handled = true;
                feeds_->set_turn_card_arrow_col((unsigned)val);
            }
            if (get_long("turn_card_text_col", &val) && val >= 0 && val <= 5) {
                handled = true;
                feeds_->set_turn_card_text_col((unsigned)val);
            }
            if (msg.count("turn_card_top_x") || msg.count("turn_card_top_y")) {
                long tx = feeds_->turn_card_top_x(), ty = feeds_->turn_card_top_y();
                get_long("turn_card_top_x", &tx);
                get_long("turn_card_top_y", &ty);
                if (tx >= -320 && tx <= 320 && ty >= -160 && ty <= 240) {
                    handled = true;
                    feeds_->set_turn_card_top_offset((int)tx, (int)ty);
                }
            }
            if (msg.count("turn_card_bot_x") || msg.count("turn_card_bot_y")) {
                long bx = feeds_->turn_card_bot_x(), by = feeds_->turn_card_bot_y();
                get_long("turn_card_bot_x", &bx);
                get_long("turn_card_bot_y", &by);
                if (bx >= -320 && bx <= 320 && by >= -240 && by <= 160) {
                    handled = true;
                    feeds_->set_turn_card_bot_offset((int)bx, (int)by);
                }
            }
            HudFilter f = feeds_->hud_filter();
            bool f_changed = false;
            if (get_long("hud_bg_mode", &val) && val >= 0 && val <= 2) { f.enabled = (int)val; f_changed = true; }
            if (get_long("hud_bg_fade", &val) && val >= 0 && val <= 100) { f.fade = (int)val; f_changed = true; }
            if (get_long("hud_bg_cut", &val) && val >= 120 && val <= 245) { f.cut = (int)val; f_changed = true; }
            if (get_long("hud_bg_detail", &val) && val >= 0 && val <= 100) { f.detail = (int)val; f_changed = true; }
            if (get_long("hud_bg_green", &val) && val >= 0 && val <= 100) { f.green = (int)val; f_changed = true; }
            if (get_long("hud_bg_warm", &val) && val >= 0 && val <= 100) { f.warm = (int)val; f_changed = true; }
            if (get_long("hud_bg_gain", &val) && val >= 70 && val <= 140) { f.gain = (int)val; f_changed = true; }
            if (get_long("hud_bg_top", &val) && val >= 0 && val <= 120) { f.top = (int)val; f_changed = true; }
            if (get_long("hud_bg_bottom", &val) && val >= 0 && val <= 120) { f.bottom = (int)val; f_changed = true; }
            if (get_long("hud_bg_left", &val) && val >= 0 && val <= 120) { f.left = (int)val; f_changed = true; }
            if (get_long("hud_bg_right", &val) && val >= 0 && val <= 120) { f.right = (int)val; f_changed = true; }
            if (get_long("hud_bg_side", &val) && val >= 0 && val <= 120) { f.left = f.right = (int)val; f_changed = true; }
            if (f_changed) {
                handled = true;
                feeds_->set_hud_filter(f);
            }
            if (!handled)
                log_warn("control: unknown or malformed command %s", cmd.c_str());
        } else {
            log_warn("control: unknown or malformed command %s", cmd.c_str());
        }
    }
    void on_owner_connected() override
    {
        log_seq_ = 0;
        last_.clear();
    }

    /* The navigation's next manoeuvre (guidance_link.h); none while it
     * does not guide. */
    void set_guided(const Maneuver &m)
    {
        choice_.set_guided(m);
        show_maneuver();
    }

    /* Each pass of the main loop, with whether the navigation guides: saves
     * a size due; the app's example ends once its time is up, whether or not
     * the app's own end came, and a slider's example once the navigation
     * guides. */
    void tick(int64_t now, bool guiding)
    {
        card_->tick(now);
        const bool yielded = choice_.set_guiding(guiding);
        if (hud_preview_ && now >= hud_preview_until_ms_) {
            hud_preview_ = false;
            feeds_->set_hud_preview(false, now);
            show_maneuver();
        }
        if (choice_.expire(now) || yielded) {
            log_info("turn card: the app's example ends");
            show_maneuver();
        }
    }

    void report_logs()
    {
        if (control_->owner_fd() < 0)
            return;
        std::vector<std::string> lines;
        log_lines_since(&log_seq_, &lines);
        for (const std::string &l : lines)
            control_->send("{\"ev\":\"log\",\"line\":" + json_escape(l) + "}");
    }

    void report(const std::string &status)
    {
        if (control_->owner_fd() < 0)
            return;
        if (status != last_) {
            last_ = status;
            control_->send(status);
        }
        report_logs();
    }

private:
    /* The card shows the HUD preview while active, else the app's example
     * while it lasts, else the navigation's manoeuvre merged with bus extras. */
    void show_maneuver()
    {
        if (hud_preview_) {
            feeds_->set_maneuver(preview_maneuver_);
            return;
        }
        Maneuver m = choice_.shown();
        if (m.kind != Maneuver::None) {
            if (m.remaining_dist.empty() && !extra_rem_dist_.empty())
                m.remaining_dist = extra_rem_dist_;
            if (m.remaining.empty() && !extra_rem_time_.empty())
                m.remaining = extra_rem_time_;
            if (m.lanes.empty() && !extra_lanes_.empty())
                m.lanes = extra_lanes_;
        }
        feeds_->set_maneuver(m);
    }

    MapFeeds *feeds_;
    GuideSetting *guide_;
    bool id8_;
    TurnCardSetting *card_;
    CardChoice choice_;
    std::string extra_rem_dist_;
    std::string extra_rem_time_;
    std::string extra_lanes_;
    bool hud_preview_ = false;
    int64_t hud_preview_until_ms_ = 0;
    Maneuver preview_maneuver_;
    Control *control_ = nullptr;
    std::string test_layout_;
    uint64_t log_seq_ = 0;
    std::string last_;
};

/* A file's modification time (CLOCK_REALTIME ns) as monotonic ms. */
int64_t monotonic_ms_of(int64_t mtime_ns)
{
    struct timespec rt;
    clock_gettime(CLOCK_REALTIME, &rt);
    const int64_t real_ms = (int64_t)rt.tv_sec * 1000 + rt.tv_nsec / 1000000;
    return now_ms() - (real_ms - mtime_ns / 1000000);
}

/* The map's layout (layout_state.h), for CarPlay's stream and Android
 * Auto's: carplay's and aapd's session tables and the catalogue read again
 * when they change, their view notices (aapd's by its sender, the user
 * aapd runs as), each one's select request, and what the decoder serves. */
class Layouts {
public:
    Layouts(uint32_t map_w, uint32_t map_h, const std::string &group, const SourceCrop &src_crop, bool id8)
        : p_{Projection("layouts", "carplay", kSessionFile, kLayoutRequest, map_w, map_h),
             Projection("aa layouts", "aapd", kAaSessionFile, kAaRequest, map_w, map_h)},
          src_crop_(src_crop)
    {
        std::string err;
        if (id8) return;
        if (!make_layout_dir(kLayoutDir, group, &err))
            log_warn("layouts: %s", err.c_str());
        fd_ = bind_view_socket(kViewSocket, group, &err);
        if (fd_ < 0)
            log_warn("layouts: the view notices' socket: %s; carplay declares no layouts", err.c_str());
        if (const passwd *pw = getpwnam(kAapdUser))
            aapd_uid_ = pw->pw_uid;
    }
    ~Layouts()
    {
        if (fd_ >= 0) {
            close(fd_);
            unlink(kViewSocket);
        }
    }
    int fd() const { return fd_; }

    /* Each view notice waiting on the socket, to the state of its sender's
     * projection; any other datagram (carplay's gate probe) ignored. */
    void read_notices()
    {
        char buf[128];
        union {
            cmsghdr h;
            char b[CMSG_SPACE(sizeof(ucred))];
        } c;
        for (;;) {
            iovec iov = {buf, sizeof buf};
            msghdr m;
            memset(&m, 0, sizeof m);
            m.msg_iov = &iov;
            m.msg_iovlen = 1;
            m.msg_control = c.b;
            m.msg_controllen = sizeof c.b;
            const ssize_t n = recvmsg(fd_, &m, MSG_DONTWAIT);
            if (n <= 0)
                break;
            const cmsghdr *h = CMSG_FIRSTHDR(&m);
            uid_t uid = (uid_t)-1;
            if (h && h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_CREDENTIALS) {
                ucred cr;
                memcpy(&cr, CMSG_DATA(h), sizeof cr);
                uid = cr.uid;
            }
            /* no credentials, or no such user: carplay's */
            Projection &p = p_[aapd_uid_ != (uid_t)-1 && uid == aapd_uid_ ? kAa : kCarPlay];
            ViewNotice v;
            if (n < 5 || memcmp(buf, "view ", 5) != 0)
                continue;
            if (!parse_notice(buf, (size_t)n, &v)) {
                log_warn("%s: a view notice that is not \"view <w> <h> <x> <y> <ms>\": ignored", p.name);
                continue;
            }
            const char *why = p.state.notice(v);
            log_info("%s: view notice %ux%u+%u+%u at %lld ms%s%s", p.name, v.w, v.h, v.x, v.y, (long long)v.ms,
                     why ? ": ignored, " : "", why ? why : "");
        }
    }

    bool has_phone_layout() const { return p_[kCarPlay].state.has_phone_layout(); }

    void tick(int64_t now, const std::string &wanted, bool phone, VideoProducer *producer)
    {
        if (now - read_ms_ >= kReadMs) {
            read_ms_ = now;
            std::string text;
            for (int k = 0; k < kProjections; k++) {
                Projection &p = p_[k];
                /* read only when its stamp changed; taken only while the
                 * process that wrote it runs (carplay, aapd) */
                FileStamp ss = stamp_file(p.session_file);
                if (ss == p.session) {
                    if (p.writer && !runs_as(p.writer, p.who)) {
                        log_info("%s: %s (process %ld) that wrote %s has ended; no layouts", p.name, p.who, p.writer,
                                 p.session_file);
                        p.writer = 0;
                        p.state.set_session(LayoutSession(), -1);
                        log_info("%s", describe(k).c_str());
                    }
                    continue;
                }
                ss = stamp_file(p.session_file, &text);
                p.session = ss;
                LayoutSession s;
                const char *why = ss.exists ? parse_session(text, &s) : nullptr;
                if (why)
                    log_warn("%s: %s: %s; no layouts", p.name, p.session_file, why);
                const bool alive = !why && ss.exists && runs_as(s.pid, p.who);
                if (!why && ss.exists && !alive) {
                    log_warn("%s: %s: its writer (process %ld) is not a running %s; no layouts", p.name, p.session_file,
                             s.pid, p.who);
                    s = LayoutSession();
                }
                p.writer = alive ? s.pid : 0;
                /* Android Auto's stream of aapd's plan (its file says so)
                 * without areas: the map alone */
                if (k == kAa && !s.declared && alive)
                    s = aa_fallback_session(src_crop_);
                /* never later than now: the wall clock may have gone back
                 * since it was written (the time set after boot) */
                p.state.set_session(s, ss.exists ? std::min(monotonic_ms_of(ss.mtime_ns), now) : -1);
                log_info("%s", describe(k).c_str());
            }
            FileStamp cs = stamp_file(kCatalogueFile);
            if (cs != catalogue_)
                cs = stamp_file(kCatalogueFile, &text);
            if (cs != catalogue_) {
                catalogue_ = cs;
                std::vector<CatalogueLayout> c;
                const char *why = cs.exists ? parse_catalogue(text, &c) : nullptr;
                if (why)
                    log_warn("layouts: %s: %s; the built-in layouts only", kCatalogueFile, why);
                for (Projection &p : p_)
                    p.state.set_catalogue(c);
            }
        }
        for (int k = 0; k < kProjections; k++) {
            Projection &p = p_[k];
            p.state.set_desired(k == kCarPlay && phone && wanted.empty() ? kPhoneLayout : wanted);
            std::string text, err;
            if (p.state.request(now, &text)) {
                if (write_request(p.request_file, text, &err))
                    log_info("%s: asked %s for %s", p.name, p.who, text.substr(0, text.size() - 1).c_str());
                else
                    log_warn("%s: the select request could not be written: %s", p.name, err.c_str());
            }
            const LayoutServe &s = p.state.serve();
            if (s.n != p.served) {
                p.served = s.n;
                producer->set_layout(s, k);
                log_info("%s", describe(k).c_str());
            }
        }
    }

    /* The diagnostics' lines. */
    std::string report(const VideoProducer &producer) const
    {
        const std::string sw = producer.layout_switch();
        return describe(kCarPlay) + "\n" + describe(kAa) + (sw.empty() ? std::string() : "; last switch: " + sw) + "\n";
    }

private:
    static const int64_t kReadMs = 250;
    /* the producer's layout streams */
    static const int kCarPlay = 0, kAa = 1, kProjections = 2;
    struct Projection {
        Projection(const char *n, const char *w, const char *sf, const char *rf, uint32_t map_w, uint32_t map_h)
            : name(n), who(w), session_file(sf), request_file(rf), state(map_w, map_h)
        {
        }
        const char *name, *who, *session_file, *request_file;
        LayoutState state;
        FileStamp session;
        long writer = 0;   /* the process of the session taken */
        uint64_t served = 0;
    };
    std::string describe(int k) const
    {
        std::string d = p_[k].state.describe();
        return k == kAa ? "aa " + d : d;
    }
    Projection p_[kProjections];
    SourceCrop src_crop_;
    uid_t aapd_uid_ = (uid_t)-1;
    int fd_ = -1;
    int64_t read_ms_ = -kReadMs;
    FileStamp catalogue_;
};

int serve(Config cfg)
{
    if (cfg.has("log_file"))
        log_to_file(cfg.str("log_file"), log_file_cap(cfg.num("log_file_kb")), "waze-on-cluster", WOC_VERSION);
    if (access(kUnreadLocalConf, F_OK) == 0)
        log_info("%s is not read: the shipped settings, the app's and the opt-in ones apply", kUnreadLocalConf);
    load_map_state(&cfg, cfg.str("map_state_file"));
    load_features(&cfg, cfg.str("features_file"));
    VideoConfig vc;
    vc.fifo_path = cfg.str("fifo_path");
    vc.carplay_group = cfg.str("carplay_group");
    vc.udp_port = (uint16_t)cfg.num("udp_port");
    vc.avb_stream = cfg.str("avb_stream");
    vc.drm_device = cfg.str("drm_device");
    const bool id8 = head_unit_generation() == 8;
    const std::string tex_key = id8 ? "id8_tex_size" : "tex_size";
    if (!cfg.size(tex_key.c_str(), &vc.tex_width, &vc.tex_height)) {
        log_error("%s must be WxH", tex_key.c_str());
        return 1;
    }
    if (const char *e = texture_size_error(vc.tex_width, vc.tex_height)) {
        log_error("%s %ux%u: %s", tex_key.c_str(), vc.tex_width, vc.tex_height, e);
        return 1;
    }
    if (id8)
        log_info("iDrive 8: the cluster draws CarPlay's map itself; the HUD map from %s, its pictures scaled to %ux%u",
                 vc.avb_stream.c_str(), vc.tex_width, vc.tex_height);
    else if (const char *why = parse_source_crop(cfg.str("src_crop"), &vc.src_crop))
        log_warn("src_crop = %s is ignored: %s; the whole picture is the map", cfg.str("src_crop").c_str(), why);
    struct Range { const char *key; long lo, hi; } ranges[] = {
        {"dirty_threshold", 0, 64}, {"dirty_settle_ms", 0, 3600000}, {"tex_level_bits", 0, 3},
        {"target_fps", 0, 60},      {"picture_fps", 0, 60},          {"pan_blocks", 0, 1},
        {"stall_ms", 1000, 600000},
        {"cluster", 0, 1},          {"hud", 0, 1},                   {"hud_nav_only", 0, 1},      {"hud_fps", 1, 30},
        {"hud_width_pct", 0, 100},  {"hud_offset_x", -800, 800},     {"hud_offset_y", -800, 800},
        {"hud_scale_down", 0, 1},   {"hud_round_corners", 0, 1},     {"hud_black_background", 0, 1},
        {"hud_keep_shown", 0, 1},
        {"hud_map_mode", 0, 2},     {"hud_trigger_m", 50, 2000},     {"hud_zoom", 0, 1},          {"hud_zoom_pct", 110, 220}, {"hud_crop_left", 0, 45}, {"hud_crop_right", 0, 45}, {"hud_ceil_y", 0, 240}, {"hud_floor_y", 0, 200},
        {"hud_card", 0, 1},         {"hud_show_arrow", 0, 1},        {"hud_show_road", 0, 1},
        {"hud_show_eta", 0, 1},     {"hud_show_lanes", 0, 1},        {"hud_lanes_anchor", 0, 1},      {"hud_lanes_style", 0, 1}, {"hud_card_plate", 0, 1},        {"hud_card_size", 75, 150},
        {"hud_card_x", -400, 400},  {"hud_card_y", -240, 480},       {"hud_card_swap", 0, 1},
        {"hud_arrow_size", 75, 200},{"hud_arrow_x", -400, 560},      {"hud_arrow_y", -240, 480},
        {"hud_road_size", 75, 150}, {"hud_road_x", -480, 480},       {"hud_road_y", -240, 480},
        {"hud_eta_size", 75, 150},  {"hud_eta_x", -640, 480},        {"hud_eta_y", -240, 480},        {"hud_lanes", 0, 1},
        {"hud_arrow_col", 0, 5},    {"hud_text_col", 0, 5},
        {"hud_speed_arrow", 0, 1},  {"hud_speed_arrow_size", 60, 160}, {"hud_speed_arrow_x", -400, 400}, {"hud_speed_arrow_y", -420, 420},
        {"turn_card_alpha", 0, 100},{"turn_card_arrow_col", 0, 5},   {"turn_card_text_col", 0, 5},{"turn_card_top_x", -320, 320},  {"turn_card_top_y", -160, 240},
        {"turn_card_bot_x", -320, 320}, {"turn_card_bot_y", -240, 160},
        {"hud_bg_mode", 0, 2},      {"hud_bg_fade", 0, 100},         {"hud_bg_cut", 120, 245},
        {"hud_bg_detail", 0, 100},  {"hud_bg_green", 0, 100},        {"hud_bg_warm", 0, 100},
        {"hud_bg_gain", 70, 140},   {"hud_bg_top", 0, 120},          {"hud_bg_bottom", 0, 120},   {"hud_bg_left", 0, 120},     {"hud_bg_right", 0, 120},   {"hud_bg_side", 0, 120},
        {"freeze_ms", 0, 600000},   {"freeze_min_fps", 1, 60},       {"alt_screen_port", 0, 65535},
        {"idle_ms", 1000, 600000},  {"blank_ms", 1000, 600000},
        {"alt_screen_uid", 0, 4294967294L}, {"hosted_vpp_scale", 0, 1},
        {"always_packed", 0, 1},     {"map_updates", 0, 1}};
    for (const Range &r : ranges)
        if (cfg.num(r.key) < r.lo || cfg.num(r.key) > r.hi) {
            log_error("%s must be from %ld to %ld", r.key, r.lo, r.hi);
            return 1;
        }
    vc.tex_level_bits = (uint32_t)cfg.num("tex_level_bits");
    vc.stall_ms = (int)cfg.num("stall_ms");
    vc.picture_fps = (unsigned)cfg.num("picture_fps");
    if (vc.picture_fps) {
        /* At least as many pictures as the cluster, the HUD (the app turns it
         * on at run time) and the freeze watch take. */
        const struct { const char *key; unsigned fps; } floors[] = {
            {"target_fps", (unsigned)cfg.num("target_fps")},
            {"hud_fps", (unsigned)cfg.num("hud_fps")},
            {"freeze_min_fps", cfg.num("freeze_ms") ? (unsigned)cfg.num("freeze_min_fps") : 0u}};
        for (const auto &f : floors)
            if (vc.picture_fps < f.fps) {
                log_warn("picture_fps %u is below %s %u: %u instead", vc.picture_fps, f.key, f.fps, f.fps);
                vc.picture_fps = f.fps;
            }
        log_info("waze: pictures at most %u a second (picture_fps); the frames between are decoded without one", vc.picture_fps);
    }
    /* While another app's layer holds the map's rate (others_fps), the
     * pictures follow it, never below what the HUD and the freeze watch
     * take (picture_rate). */
    const unsigned target_fps = (unsigned)cfg.num("target_fps");
    const unsigned picture_floor = std::max((unsigned)cfg.num("hud_fps"),
                                            cfg.num("freeze_ms") ? (unsigned)cfg.num("freeze_min_fps") : 0u);
    unsigned fps_cap = 0;
    vc.freeze.ms = (unsigned)cfg.num("freeze_ms");
    vc.freeze.min_fps = (unsigned)cfg.num("freeze_min_fps");
    vc.freeze.blank_ms = (unsigned)cfg.num("blank_ms");

    FeedConfig fc;
    fc.socket = cfg.str("render_socket");
    if (const char *why = parse_map_rect(cfg.str("map_rect"), &fc.rect))
        log_warn("map_rect = %s is ignored: %s; the map area instead", cfg.str("map_rect").c_str(), why);
    fc.hud_width_pct = (unsigned)cfg.num("hud_width_pct");
    if (fc.hud_width_pct && fc.hud_width_pct < 20) {
        log_warn("hud_width_pct %u: 0 or 20-100; the default box instead", fc.hud_width_pct);
        fc.hud_width_pct = 0;
    }
    fc.hud_offset_x = (int)cfg.num("hud_offset_x");
    fc.hud_offset_y = (int)cfg.num("hud_offset_y");
    fc.hud_keep_shown = !id8 && cfg.num("hud_keep_shown") != 0;
    fc.scale_down = cfg.num("hud_scale_down") != 0;
    fc.hud_round_corners = cfg.num("hud_round_corners") != 0;
    fc.hud_black_background = cfg.num("hud_black_background") != 0;
    fc.hud_map_mode = (int)cfg.num("hud_map_mode");
    fc.hud_nav_only = cfg.num("hud_nav_only") != 0;
    fc.hud_trigger_m = (int)cfg.num("hud_trigger_m");
    fc.hud_zoom = cfg.num("hud_zoom") != 0;
    fc.hud_zoom_pct = (unsigned)cfg.num("hud_zoom_pct");
    fc.hud_crop_left = (unsigned)cfg.num("hud_crop_left");
    fc.hud_crop_right = (unsigned)cfg.num("hud_crop_right");
    fc.hud_ceil_y = (unsigned)cfg.num("hud_ceil_y");
    fc.hud_floor_y = (unsigned)cfg.num("hud_floor_y");
    fc.hud_card = cfg.num("hud_card") != 0;
    fc.hud_show_arrow = cfg.num("hud_show_arrow") != 0;
    fc.hud_show_road = cfg.num("hud_show_road") != 0;
    fc.hud_show_eta = cfg.num("hud_show_eta") != 0;
    fc.hud_show_lanes = cfg.num("hud_show_lanes") != 0;
    fc.hud_lanes_anchor = (unsigned)cfg.num("hud_lanes_anchor");
    fc.hud_lanes_style = (unsigned)cfg.num("hud_lanes_style");
    fc.hud_card_plate = cfg.num("hud_card_plate") != 0;
    fc.hud_card_size = (unsigned)cfg.num("hud_card_size");
    fc.hud_card_x = (int)cfg.num("hud_card_x");
    fc.hud_card_y = (int)cfg.num("hud_card_y");
    fc.hud_card_swap = cfg.num("hud_card_swap") != 0;
    fc.hud_arrow_size = (unsigned)cfg.num("hud_arrow_size");
    fc.hud_arrow_x = (int)cfg.num("hud_arrow_x");
    fc.hud_arrow_y = (int)cfg.num("hud_arrow_y");
    fc.hud_road_size = (unsigned)cfg.num("hud_road_size");
    fc.hud_road_x = (int)cfg.num("hud_road_x");
    fc.hud_road_y = (int)cfg.num("hud_road_y");
    fc.hud_eta_size = (unsigned)cfg.num("hud_eta_size");
    fc.hud_eta_x = (int)cfg.num("hud_eta_x");
    fc.hud_eta_y = (int)cfg.num("hud_eta_y");
    fc.hud_arrow_col = (unsigned)cfg.num("hud_arrow_col");
    fc.hud_text_col = (unsigned)cfg.num("hud_text_col");
    fc.hud_speed_arrow = false;
    fc.hud_speed_arrow_size = (unsigned)cfg.num("hud_speed_arrow_size");
    fc.hud_speed_arrow_x = (int)cfg.num("hud_speed_arrow_x");
    fc.hud_speed_arrow_y = (int)cfg.num("hud_speed_arrow_y");
    fc.turn_card_alpha = (unsigned)cfg.num("turn_card_alpha");
    fc.turn_card_arrow_col = (unsigned)cfg.num("turn_card_arrow_col");
    fc.turn_card_text_col = (unsigned)cfg.num("turn_card_text_col");
    fc.turn_card_top_x = (int)cfg.num("turn_card_top_x");
    fc.turn_card_top_y = (int)cfg.num("turn_card_top_y");
    fc.turn_card_bot_x = (int)cfg.num("turn_card_bot_x");
    fc.turn_card_bot_y = (int)cfg.num("turn_card_bot_y");
    fc.hud_filter.enabled = (int)cfg.num("hud_bg_mode");
    fc.hud_filter.fade = (int)cfg.num("hud_bg_fade");
    fc.hud_filter.cut = (int)cfg.num("hud_bg_cut");
    fc.hud_filter.detail = (int)cfg.num("hud_bg_detail");
    fc.hud_filter.green = (int)cfg.num("hud_bg_green");
    fc.hud_filter.warm = (int)cfg.num("hud_bg_warm");
    fc.hud_filter.gain = (int)cfg.num("hud_bg_gain");
    fc.hud_filter.top = (int)cfg.num("hud_bg_top");
    fc.hud_filter.bottom = (int)cfg.num("hud_bg_bottom");
    fc.hud_filter.left = (int)cfg.num("hud_bg_left");
    fc.hud_filter.right = (int)cfg.num("hud_bg_right");
    fc.vpp_scale = cfg.num("hosted_vpp_scale") == 1;
    if (fc.vpp_scale)
        log_info("hosted_vpp_scale: a host's part of the map is cropped and scaled by the decoder, on the GPU");
    fc.always_packed = cfg.num("always_packed") == 1;
    if (fc.always_packed)
        log_info("always_packed: every update of the cluster map packed");
    fc.video.w = vc.tex_width;
    fc.video.h = vc.tex_height;
    fc.video.fps = (unsigned)cfg.num("target_fps");
    fc.video.level_bits = vc.tex_level_bits;   /* the renderer's: what makes no difference, or is rounded away */
    fc.video.dirty_threshold = (unsigned)cfg.num("dirty_threshold");
    fc.video.settle_ms = (unsigned)cfg.num("dirty_settle_ms");
    fc.video.map_updates = cfg.num("map_updates") == 1;
    fc.video.pan_blocks = cfg.num("pan_blocks") == 1 && vc.tex_height % 4 == 0;
    /* The layer's visibility follows the stream (set_stream); the renderer's
     * stall takes it down if the stream's connection outlives its frames. */
    fc.video.stall_ms = (unsigned)cfg.num("idle_ms");

    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &sigs, nullptr);
    int sig_fd = signalfd(-1, &sigs, SFD_CLOEXEC);
    if (sig_fd < 0) { log_error("signalfd: %s", strerror(errno)); return 1; }

    GuideSetting guide(cfg.str("hide_bmw_guidance"), cfg.str("state_file"));
    fc.guide_hold = !id8 && guide.hide();
    if (id8) {
        vc.fifo_path.clear();
        vc.udp_port = 0;
    }

    std::string err;
    VideoProducer producer(vc);
    if (id8) {
        LayoutServe mid;
        mid.id = "ic_box_mid";
        mid.crop = mid_hud();
        producer.set_layout(mid);
    }
    MapFeeds feed(fc, !id8 && cfg.num("cluster") == 1, cfg.num("hud") == 1, (unsigned)cfg.num("hud_fps"));
    TurnCardSetting card(cfg.str("turn_card"), cfg.str("turn_card_state_file"));
    if (!id8) {
        feed.set_turn_card_size(card.size_pct());
        feed.set_turn_card(card.mode() != TurnCardSetting::Off, card.mode() == TurnCardSetting::Top);
    }
    Server server(&feed, &guide, &card, id8);
    Control control(&server);
    server.set_control(&control);
    if (!control.listen(cfg.str("socket_path"), (unsigned)std::strtoul(cfg.str("socket_mode").c_str(), nullptr, 8),
                        cfg.str("socket_group"), &err)) {
        log_error("%s", err.c_str());
        return 1;
    }
    /* The navigation's guidance and manoeuvres (the loop starts it; after
     * the signal mask: vsomeip's threads leave SIGINT and SIGTERM to
     * sig_fd). */
    GuidanceLink guidance;
    guidance.set_hook_socket(cfg.str("guidance_socket"));
    CidVisionClient cid_vision;
    bool seen_native_lanes = false;
    int64_t nav_stopped_ms = -1;
    bool guided = false, guidance_tried = cfg.num("guidance") != 1;
    if (guidance_tried)
        log_info("guidance: off; the turn card shows the app's example only, and the map stays over BMW's route");

    PictureShare share("/run/waze-on-cluster/pictures", "tm_oap_app");
    if (!share.listen(&err))
        log_warn("pictures: not shared: %s", err.c_str());

    std::vector<uint8_t> frame;
    StatusLog status_log;
    int64_t last_status_write = -1;
    int64_t last_status_report = -1;
    uint32_t errs_logged = 0;
    int64_t errs_logged_ms = -60000;
    AltScreen alt((uint16_t)cfg.num("alt_screen_port"), (uint32_t)cfg.num("alt_screen_uid"), {"/proc/net/tcp6", "/proc/net/tcp"},
                  "/proc/net/snmp");
    StreamLiveness liveness(vc.stall_ms);
    NativeSession native;
    HighArea high_area;
    Layouts layouts(vc.tex_width, vc.tex_height, vc.carplay_group, vc.src_crop, id8);
    KeyframeAsk keyframe_ask;
    uint64_t keyframe_seq = 0;
    bool keyframe_said = false;   /* a request that could not be written, said once an episode */
    /* carplay watches the request's folder from its own start (keyframe_ask.h) */
    if (!id8 && !make_request_folder(kKeyframeRequest, &err))
        log_warn("waze: keyframe requests: %s", err.c_str());
    std::string last_detail;
    std::string status;
    std::string last_status_json;
    std::string last_probe_txt;
    std::string last_layouts_line;
    bool active = true;
    bool last_active = true;
    bool last_live = false;
    bool last_frozen = false;
    bool last_stream_lost = false;
    Picture last_picture = Picture::None;
    AltScreen::State alt_state = AltScreen::Unknown;
    int64_t alt_read_ms = 0;
    bool map_aa = false;   /* the map is Android Auto's, as far as can be told */
    std::vector<pollfd> p;
    p.reserve(8);
    int exit_code = 0;
    for (;;) {
        if (!guidance_tried) {
            guidance_tried = true;
            guided = guidance.start(&err);
            if (!guided)
                log_warn("guidance: %s; the turn card shows the app's example only, and the map stays over BMW's route", err.c_str());
        }
        p.clear();
        p.push_back(pollfd{sig_fd, POLLIN, 0});
        p.push_back(pollfd{control.listen_fd(), POLLIN, 0});
        p.push_back(pollfd{control.owner_fd(), POLLIN, 0});
        p.push_back(pollfd{producer.ready_fd(), POLLIN, 0});
        const size_t feed_fds_from = feed.poll_fds(&p);   /* each target's renderer socket and scale-worker wakeup fd */
        if (guided)
            p.push_back(pollfd{guidance.fd(), POLLIN, 0});   /* a new manoeuvre */
        if (guided && guidance.hook_fd() >= 0)
            p.push_back(pollfd{guidance.hook_fd(), POLLIN, 0});   /* the phone's own guidance */
        const size_t share_at = p.size();
        share.poll_fds(&p);
        const size_t view_at = p.size();
        if (layouts.fd() >= 0)
            p.push_back(pollfd{layouts.fd(), POLLIN, 0});   /* carplay's and aapd's view notices */
        /* A decoded frame wakes it (the producer's ready fd), and so do the
         * renderer's socket and each scale worker's eventfd; otherwise poll
         * every 250 ms while active or disconnected, and every 1000 ms while
         * idle and connected. */
        const int64_t wake = feed.wake_in_ms(now_ms());
        const int base_poll = (!active && feed.connected()) ? 1000 : 250;
        int n = poll(p.data(), p.size(), wake >= 0 && wake < base_poll ? (int)wake : base_poll);
        if (n < 0 && errno != EINTR)
            break;
        if (p[0].revents & POLLIN)
            break;
        bool control_ev = false;
        if (control.owner_fd() >= 0 && (p[2].revents & (POLLIN | POLLHUP | POLLERR))) {
            control.on_owner_readable();
            control_ev = true;
        }
        if (p[1].revents & POLLIN) {
            control.on_listen_readable();
            control_ev = true;
        }
        if (view_at < p.size() && (p[view_at].revents & POLLIN))
            layouts.read_notices();
        share.poll(p, share_at);
        Maneuver next;
        if (guided && guidance.take(&next))   /* each pass: it also subscribes once due */
            server.set_guided(next);
        const int64_t now = now_ms();
        const bool guiding_now = guided && (guidance.guiding() == 1 || guidance.on_hook());
        server.tick(now, guided && guidance.guiding() == 1);
        feed.set_bmw_route(guided && guidance.bmw_route());
        feed.set_nav_guiding(guiding_now, now);
        const bool studio_open = (control.owner_fd() >= 0);
        const bool preview_on = feed.hud_preview_on();
        static bool prev_studio_open = false;
        static int64_t studio_closed_until_ms = 0;
        if (studio_open && !prev_studio_open) {
            /* Instantly clear any active CID vision lanes when entering Settings UI */
            feed.set_vision_lanes("", nullptr, 0, 0, false);
        } else if (!studio_open && prev_studio_open) {
            /* Give BMW HMI 1.5s to finish animating from Settings back to CarPlay */
            studio_closed_until_ms = now + 1500;
        }
        prev_studio_open = studio_open;
        if (!guiding_now || (!id8 && alt_state != AltScreen::Connected)) {
            if (nav_stopped_ms < 0)
                nav_stopped_ms = now;
            if (seen_native_lanes && now - nav_stopped_ms >= 3000) {
                seen_native_lanes = false;
                log_info("guidance: native lane lock reset (ready for next navigation app)");
            }
        } else {
            nav_stopped_ms = -1;
            /* Never let Settings HUD 20s preview mock lanes poison seen_native_lanes! */
            if (!preview_on && !studio_open && !feed.maneuver().lanes.empty() && !seen_native_lanes) {
                seen_native_lanes = true;
                log_info("guidance: native CarPlay/SOMEIP lanes active; CID vision kept dormant for this navigation");
            }
        }
        /* Strict CID vision gate: ONLY capture while CarPlay (Amap) is actively navigating
         * (never idle, never BMW native nav, never while Studio Settings UI / HUD preview is open,
         * and when within 1500m of an intersection where Amap shows lane guidance). */
        const int vision_dist_m = maneuver_distance_m(feed.maneuver());
        const int vision_trig_m = feed.hud_trigger_m() + 400;
        const int vision_max_m = vision_trig_m > 1500 ? vision_trig_m : 1500;
        const bool near_junction = (vision_dist_m >= 0 && vision_dist_m <= vision_max_m);
        const bool carplay_guiding = guided && guidance.guiding() == 1 &&
                                     guidance.provider() == 1 && !guidance.bmw_route();
        const bool studio_grace = (now < studio_closed_until_ms);
        const bool want_vision = !id8 && carplay_guiding && !studio_open && !studio_grace && !preview_on &&
                                 near_junction && !seen_native_lanes && feed.hud_enabled_on() &&
                                 feed.hud_show_lanes_on() && feed.maneuver().lanes.empty();
        const std::string turn_key = std::to_string((int)feed.maneuver().kind) + "|" + feed.maneuver().road;
        cid_vision.tick(now, want_vision, turn_key, &feed);
        /* Hosts choose their own layout. A HUD on its own keeps the map alone. */
        const bool phone = card.phone() && feed.cluster() && !feed.cluster()->hosted();
        if (!id8) layouts.tick(now, server.test_layout().empty() ? feed.host_layout() : server.test_layout(), phone, &producer);
        uint64_t id = 0;
        bool same = false;
        OutputPart part;
        uint32_t frame_w = 0, frame_h = 0;
        HudPart hud_part;
        if (producer.take(&frame, &id, &same, &part, &frame_w, &frame_h, &hud_part)) {
            const std::shared_ptr<const cr::Picture> picture = producer.take_picture();
            if (!same && !picture && share.wanted())
                share.put(frame, frame_w, frame_h, part, id, now);
            if (same) {
                feed.repeat(id, now);
            } else if (picture) {
                if (!part.set())
                    feed.set_frame_size(frame_w, frame_h, hud_part);
                feed.offer_picture(picture, id, part, now);
            } else if (part.set()) {
                feed.offer_part(&frame, id, part, now);
            } else {
                if (id8 && frame_w == vc.tex_width && frame_h == vc.tex_height)   /* the high display's */
                    hud_part = high_area.part(frame.data(), frame_w, frame_h);
                feed.set_frame_size(frame_w, frame_h, hud_part);   /* a layout's, or the texture's */
                feed.offer(&frame, id, now);
            }
        }
        if (now - alt_read_ms >= 1000) {
            const AltScreen::State s = cfg.num("alt_screen_port") ? alt.read() : AltScreen::Unknown;
            if (s != alt_state)
                log_info("CarPlay's alternate-screen connection: %s",
                         s == AltScreen::Connected ? "connected" : s == AltScreen::Absent ? "absent" : "not readable");
            alt_state = s;
            alt_read_ms = now;
        }
        if (id8) {
            struct timespec boot;
            if (clock_gettime(CLOCK_BOOTTIME, &boot) == 0 &&
                native.resumed(now, (int64_t)boot.tv_sec * 1000 + boot.tv_nsec / 1000000, now_ms()))
                producer.rejoin_avb();
        }
        /* Whose map it is: the phone whose guidance the navigation shows
         * (guidingProvider: 1 CarPlay, 2 Android Auto); while none or not
         * known, Android Auto's while its stream is the 1280x720 or
         * 1920x1080 that aapd_conf.js plans and CarPlay's alternate screen
         * is not connected, CarPlay's otherwise. Without a saved choice the card
         * follows it (turn_card_setting.h). */
        const int provider = guided ? guidance.provider() : -1;
        uint32_t seq_w = 0, seq_h = 0;
        if (provider > 0)
            map_aa = provider == 2;
        else if (producer.sequence(&seq_w, &seq_h))
            map_aa = alt_state != AltScreen::Connected && ((seq_w == 1280 && seq_h == 720) || (seq_w == 1920 && seq_h == 1080));
        if (!id8 && card.set_projection(map_aa, layouts.has_phone_layout())) {
            log_info("turn card: %s on %s", card.phone() ? "phone" : card.name(), map_aa ? "Android Auto" : "CarPlay");
            feed.set_turn_card(card.mode() != TurnCardSetting::Off, card.mode() == TurnCardSetting::Top);
        }
        /* Stream 15 is shared. Only mirror known CarPlay cluster pictures. */
        const bool live = id8 ? native.live(alt_state, producer.last_frame_ms(), now, vc.stall_ms) &&
                                    provider != 2 && producer.sequence(&seq_w, &seq_h) &&
                                    seq_w == 1920 && (seq_h == 900 || seq_h == 720)
                              : liveness.live(alt_state, producer.last_frame_ms(), now);
        const VideoProducer::StreamState st = producer.update_live(live, now);
        producer.set_pictures(feed.wants_frames());
        feed.set_stream(live, st.frozen, st.picture);
        if (share.wanted()) {
            const bool shown = live && !st.frozen && st.picture == Picture::Shown && feed.wants_frames();
            std::vector<uint8_t> newest;
            /* a map standing still has no new picture for the first reader */
            if (shown && share.empty() && feed.latest(&newest, &frame_w, &frame_h, &id))
                share.put(newest, frame_w, frame_h, OutputPart(), id, now);
            share.set_shown(shown);
        }
        feed.set_picture_coming(producer.picture_pending());
        const bool renderer_ev = feed.poll(now, p, feed_fds_from);
        if (feed.fps_cap() != fps_cap) {
            fps_cap = feed.fps_cap();
            const unsigned rate = picture_rate(vc.picture_fps, fps_cap, target_fps, picture_floor);
            char pictures[48] = "a picture for every frame";
            if (rate)
                std::snprintf(pictures, sizeof pictures, "pictures at most %u a second", rate);
            if (fps_cap)
                log_info("render: %s asks for the other videos' upload (others_fps): the map at most %u updates a "
                         "second, %s",
                         feed.fps_cap_app().c_str(), target_fps ? std::min(fps_cap, target_fps) : fps_cap, pictures);
            else
                log_info("render: the map back at %u updates a second, pictures as configured", target_fps);
        }
        producer.set_picture_fps(feed.unseen() ? kUnseenFps
                                               : picture_rate(vc.picture_fps, fps_cap, target_fps, picture_floor));
        if (fc.vpp_scale)
            producer.set_part(feed.part());
        /* In the GPU's memory as long as nobody needs the pixels here: the
         * apps that read the map's pictures do (picture_share.h). iDrive
         * 7's renderer alone takes them. */
        producer.want_pictures(!id8 && !share.wanted() && feed.wants_pictures());
        const std::shared_ptr<const cr::PictureSet> set = producer.pictures();
        producer.use_pictures(!share.wanted() && feed.pictures(set) ? set : nullptr);
        /* No way back to system memory from a failure: that would hide it. */
        const std::string failure = !producer.failure().empty() ? producer.failure()
                                    : feed.cluster()            ? feed.cluster()->failure()
                                                                : std::string();
        if (!failure.empty()) {
            log_error("the map's pictures failed: %s; starting again", failure.c_str());
            exit_code = 1;
            break;
        }
        producer.retry_sources(now);
        const bool stream_changed = live != last_live || st.frozen != last_frozen || st.picture != last_picture ||
                                    st.stream_lost != last_stream_lost;
        last_live = live;
        last_frozen = st.frozen;
        last_picture = st.picture;
        last_stream_lost = st.stream_lost;
        const bool status_write_due = last_status_write < 0 || now - last_status_write >= 1000;
        const bool status_due = last_status_report < 0 || now - last_status_report >= 500 ||
                                control_ev || renderer_ev || stream_changed || status_write_due;
        if (status_due) {
            FeedStatus fs = feed.status(producer.decode_status(), producer.stream_reason());
            /* iDrive 8's cluster feed is always off: only the HUD's counts there */
            active = live || control.owner_fd() >= 0 || (fs.state != "idle" && !(id8 && fs.state == "off")) ||
                     (fs.hud_state != "off" && fs.hud_state != "idle");
            if (id8) native_cluster(&fs, live);
            status = status_line(fs, card,
                                 turn_card_blocked(guided && !guidance.on_hook() && card.mode() != TurnCardSetting::Off &&
                                                       feed.card_has_map(),
                                                   guidance.guiding(), guidance.nav_view()));
            /* The frame rate changes the status every second; the log keeps
             * to its state, reason and target, so the app's last lines are not
             * all status. */
            if (status_log.due(fs, now))
                log_info("status %s", status.c_str());
            server.report(status);
            last_status_report = now;
        } else {
            server.report_logs();
        }
        if (status_write_due) {
            FrameTally::Minute m;
            StreamHealth::Minute sm;
            Backlog::Minute bm;
            FrameTiming::Minute tm;
            uint64_t overflows = 0;
            if (producer.minute(now, &m, &sm, &bm, &tm, &overflows)) {
                const unsigned paced = (unsigned)producer.take_paced();
                char paced_text[48] = "";
                if (vc.picture_fps || paced)
                    std::snprintf(paced_text, sizeof paced_text, ", %u without one for picture_fps", paced);
                log_info("waze: %u frames decoded in the last minute, %u without a picture to catch up%s, %u changed, "
                         "%u corrupted; the last picture is %s; %u losses (%u packets), %llu dropped by the receive "
                         "queue; packets waited %.1f ms on average, %lld ms at most",
                         m.frames + bm.skipped + paced, bm.skipped, paced_text, m.changed, sm.corrupted,
                         m.blank ? "blank" : "not blank",
                         sm.losses, sm.lost, (unsigned long long)overflows, bm.wait_us.mean() / 1000.0,
                         (long long)(bm.wait_us.max / 1000));
                log_info("waze: %s", FrameTiming::describe(tm).c_str());
            }
            producer.track_keyframe_wait(now);
            /* While the picture is lost or damaged on CarPlay's cluster stream —
             * or when a CarPlay navigation app (such as Baidu Maps) stops pushing
             * alternate-screen frames for >= 10 s while navigation stays active
             * — ask carplay to request a keyframe / ShowUI wakeup (keyframe_ask.h). */
            const bool stream_stalled = guiding_now && !id8 && alt_state == AltScreen::Connected &&
                                        producer.last_frame_ms() >= 0 && (now - producer.last_frame_ms() >= 10000);
            std::string ask_line;
            const KeyframeAsk::Ask ask = keyframe_ask.sample(
                now, producer.stream_lost() || producer.keyframe_stall_ms(now) >= StreamHealth::kLostMs || stream_stalled,
                producer.stream_damaged(), !id8 && alt_state == AltScreen::Connected, producer.last_frame_ms(), &ask_line);
            if (!ask_line.empty())
                log_info("%s", ask_line.c_str());
            if (!keyframe_ask.asks())
                keyframe_said = false;
            if (ask != KeyframeAsk::None &&
                !write_request(kKeyframeRequest, KeyframeAsk::request_text(ask, ++keyframe_seq), &err) && !keyframe_said) {
                log_warn("waze: the keyframe request could not be written: %s", err.c_str());
                keyframe_said = true;
            }
            const std::string detail = producer.stream_detail();
            if (producer.stream_lost() && detail != last_detail)
                log_warn("waze: stream lost: %s", detail.c_str());
            const bool detail_changed = detail != last_detail;
            last_detail = detail;
            /* New decode errors, at most once a minute. */
            std::string last_err;
            const uint32_t errs = producer.decode_errors(&last_err);
            if (errs != errs_logged && now - errs_logged_ms >= 60000) {
                log_warn("waze: %u decode errors so far, the last: %s", errs, last_err.c_str());
                errs_logged = errs;
                errs_logged_ms = now;
            }
            const bool status_changed = status != last_status_json;
            if (status_changed) {
                write_sibling_file(cfg.str("fifo_path"), "status.json", status);
                last_status_json = status;
            }
            /* The framing probe and the renderer's own status (targets, the
             * map layer's writes, the upload cap), for the diagnostics. When
             * completely idle, skip the 1 s probe rebuild/rewrite and report
             * request once the idle snapshot is written; a change of the
             * layouts' line (session, notice, request, layout served) is
             * written within the second. */
            const std::string layouts_line = layouts.report(producer);
            const bool layouts_changed = layouts_line != last_layouts_line;
            last_layouts_line = layouts_line;
            if (active || last_active || status_changed || detail_changed || layouts_changed || last_probe_txt.empty()) {
                const std::string probe_txt =
                    producer.probe_report() + "stream: " + (detail.empty() ? "whole" : detail) +
                    (keyframe_ask.asks() ? "; " + std::to_string(keyframe_ask.asks()) + " keyframe requests" : std::string()) +
                    "\n" + layouts_line + feed.report();
                if (probe_txt != last_probe_txt) {
                    write_sibling_file(cfg.str("fifo_path"), "probe.txt", probe_txt);
                    last_probe_txt = probe_txt;
                }
                if (active || last_probe_txt.empty())
                    feed.request_report();
            }
            last_active = active;
            last_status_write = now;
        }
    }
    log_info("stopped");
    return exit_code;
}

void usage()
{
    std::fprintf(stderr,
                 "usage: waze-on-cluster [-c FILE] [-s key=value]... [bench-pack I420_FILE]\n");
}

/* Times pan_blocks' packing (4:2:0 to RGB and the block fit) of each
 * tex_size I420 frame in the file on 1 to 4 threads, ten rounds each. */
int bench_pack(const Config &cfg, const char *path)
{
    uint32_t w = 0, h = 0;
    if (!cfg.size("tex_size", &w, &h) || texture_size_error(w, h) || h % 4) {
        std::fprintf(stderr, "bench-pack: tex_size must be a valid map size with a height that is a multiple of 4\n");
        return 2;
    }
    FILE *f = std::fopen(path, "rb");
    if (!f) { std::fprintf(stderr, "bench-pack: %s: %s\n", path, strerror(errno)); return 2; }
    const size_t frame = (size_t)w * h * 3 / 2;
    std::vector<uint8_t> i420(frame);
    std::vector<std::vector<uint8_t>> atlases;
    while (atlases.size() < 64 && std::fread(i420.data(), 1, frame, f) == frame) {
        std::vector<uint8_t> a((size_t)w * atlas_height(h));
        std::memcpy(a.data(), i420.data(), (size_t)w * h);
        const uint8_t *u = i420.data() + (size_t)w * h, *v = u + (size_t)w / 2 * (h / 2);
        for (uint32_t y = 0; y < h / 2; y++) {
            std::memcpy(&a[(size_t)(h + y) * w], u + (size_t)y * (w / 2), w / 2);
            std::memcpy(&a[(size_t)(h + y) * w + w / 2], v + (size_t)y * (w / 2), w / 2);
        }
        atlases.push_back(std::move(a));
    }
    std::fclose(f);
    if (atlases.empty()) { std::fprintf(stderr, "bench-pack: no whole %ux%u frame in %s\n", w, h, path); return 2; }
    std::vector<uint8_t> out(block_bytes(w, h));
    std::printf("bench-pack: %zu frames of %ux%u, %zu B packed each\n", atlases.size(), w, h, out.size());
    for (unsigned threads = 1; threads <= 4; threads++) {
        double sum = 0, worst = 0;
        int n = 0;
        for (int round = 0; round < 10; round++)
            for (const std::vector<uint8_t> &a : atlases) {
                const auto t0 = std::chrono::steady_clock::now();
                pack_blocks(a.data(), w, h, out.data(), threads);
                const double ms =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                sum += ms;
                worst = std::max(worst, ms);
                n++;
            }
        std::printf("bench-pack: %u thread%s: %.2f ms mean, %.2f ms max\n", threads, threads > 1 ? "s" : "",
                    sum / n, worst);
    }
    return 0;
}

}  // namespace

int main(int argc, char **argv)
{
    cld::log_name = "waze-on-cluster";
    Config cfg;
    define_keys(&cfg);
    std::string err;
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        bool has_arg = i + 1 < argc;
        if (!std::strcmp(argv[i], "-c") && has_arg) {
            if (!cfg.load(argv[++i], &err)) { std::fprintf(stderr, "waze-on-cluster: %s\n", err.c_str()); return 2; }
        } else if (!std::strcmp(argv[i], "-s") && has_arg) {
            if (!cfg.set_pair(argv[++i], &err)) { std::fprintf(stderr, "waze-on-cluster: %s\n", err.c_str()); return 2; }
        } else {
            usage();
            return 2;
        }
    }
    log_verbose = (int)cfg.num("verbose");
    signal(SIGPIPE, SIG_IGN);

    if (i == argc) {
        /* Before any source, decoder or renderer connection. The map needs
         * cluster-render's renderers, which link libvsomeip3. */
        std::string why = head_unit_refused();
        if (why.empty())
            why = head_unit_vsomeip3_refused();
        if (!why.empty())
            return serve_refused(cfg, why);
        return serve(cfg);
    }
    if (i + 2 == argc && !std::strcmp(argv[i], "bench-pack"))
        return bench_pack(cfg, argv[i + 1]);
    usage();
    return 2;
}
