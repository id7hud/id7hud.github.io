// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Robert Nisipeanu
#include "map_state.h"

#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>

#include "log.h"

namespace woc {

const char *const kMapStateKeys[63] = {
    "cluster",           "hud",               "hud_nav_only",     "hud_fps",        "hud_width_pct",  "hud_offset_x",
    "hud_offset_y",      "hud_keep_shown",    "hud_map_mode",     "hud_trigger_m",  "hud_zoom",       "hud_zoom_pct",
    "hud_crop_left",     "hud_crop_right",    "hud_ceil_y",       "hud_floor_y",    "hud_card",       "hud_show_arrow",
    "hud_show_road",     "hud_show_eta",      "hud_show_lanes",   "hud_lanes_anchor","hud_lanes_style","hud_card_plate",
    "hud_card_size",     "hud_card_x",        "hud_card_y",       "hud_card_swap",  "hud_arrow_size", "hud_arrow_x",
    "hud_arrow_y",       "hud_road_size",     "hud_road_x",       "hud_road_y",     "hud_eta_size",   "hud_eta_x",
    "hud_eta_y",         "hud_arrow_col",     "hud_text_col",     "hud_speed_arrow","hud_speed_arrow_size","hud_speed_arrow_x",
    "hud_speed_arrow_y", "hud_lanes",         "hud_bg_mode",      "hud_bg_fade",    "hud_bg_cut",     "hud_bg_detail",
    "hud_bg_green",      "hud_bg_warm",       "hud_bg_gain",      "hud_bg_top",     "hud_bg_bottom",  "hud_bg_left",
    "hud_bg_right",      "hud_bg_side",       "turn_card_alpha",  "turn_card_arrow_col","turn_card_text_col","turn_card_top_x",
    "turn_card_top_y",   "turn_card_bot_x",   "turn_card_bot_y"};

namespace {

std::string trim(const std::string &s)
{
    const size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

/* A whole number in the key's range. */
bool valid(const std::string &key, const std::string &value)
{
    char *end = nullptr;
    const long v = std::strtol(value.c_str(), &end, 10);
    if (value.empty() || *end)
        return false;
    if (key == "hud_width_pct")
        return v == 0 || (v >= 20 && v <= 100);
    if (key == "hud_fps")
        return v >= 5 && v <= 30;
    if (key == "hud_offset_x" || key == "hud_offset_y")
        return v >= -800 && v <= 800;
    if (key == "hud_map_mode" || key == "hud_bg_mode")
        return v >= 0 && v <= 2;
    if (key == "hud_trigger_m")
        return v >= 50 && v <= 2000;
    if (key == "hud_zoom_pct")
        return v >= 110 && v <= 220;
    if (key == "hud_crop_left" || key == "hud_crop_right")
        return v >= 0 && v <= 45;
    if (key == "hud_speed_arrow_size")
        return v >= 60 && v <= 160;
    if (key == "hud_ceil_y")
        return v >= 0 && v <= 240;
    if (key == "hud_floor_y")
        return v >= 0 && v <= 200;
    if (key == "hud_card_size" || key == "hud_road_size" || key == "hud_eta_size")
        return v >= 75 && v <= 150;
    if (key == "hud_arrow_size")
        return v >= 75 && v <= 200;
    if (key == "hud_card_x" || key == "hud_speed_arrow_x")
        return v >= -400 && v <= 400;
    if (key == "hud_card_y")
        return v >= -240 && v <= 480;
    if (key == "hud_speed_arrow_y")
        return v >= -420 && v <= 420;
    if (key == "turn_card_top_x" || key == "turn_card_bot_x")
        return v >= -320 && v <= 320;
    if (key == "hud_arrow_x")
        return v >= -400 && v <= 560;
    if (key == "hud_road_x")
        return v >= -480 && v <= 480;
    if (key == "hud_eta_x")
        return v >= -640 && v <= 480;
    if (key == "hud_arrow_y" || key == "hud_road_y" || key == "hud_eta_y")
        return v >= -240 && v <= 480;
    if (key == "turn_card_top_y")
        return v >= -160 && v <= 240;
    if (key == "turn_card_bot_y")
        return v >= -240 && v <= 160;
    if (key == "turn_card_alpha")
        return v >= 0 && v <= 100;
    if (key == "turn_card_arrow_col" || key == "turn_card_text_col" ||
        key == "hud_arrow_col" || key == "hud_text_col")
        return v >= 0 && v <= 5;
    if (key == "hud_bg_fade" || key == "hud_bg_detail" || key == "hud_bg_green" || key == "hud_bg_warm")
        return v >= 0 && v <= 100;
    if (key == "hud_bg_cut")
        return v >= 120 && v <= 245;
    if (key == "hud_bg_gain")
        return v >= 70 && v <= 140;
    if (key == "hud_bg_top" || key == "hud_bg_bottom" || key == "hud_bg_left" || key == "hud_bg_right" || key == "hud_bg_side")
        return v >= 0 && v <= 120;
    return v == 0 || v == 1;
}

}  // namespace

void load_map_state(cld::Config *cfg, const std::string &path)
{
    if (path.empty() || access(path.c_str(), F_OK) != 0)
        return;
    std::ifstream f(path);
    if (!f) {
        log_warn("%s: cannot read it: the map settings of the configuration instead", path.c_str());
        return;
    }
    std::string line, applied, err;
    while (std::getline(f, line)) {
        if (trim(line).empty())
            continue;
        const size_t eq = line.find('=');
        const std::string key = trim(line.substr(0, eq)), value = eq == std::string::npos ? "" : trim(line.substr(eq + 1));
        const bool known = std::find_if(std::begin(kMapStateKeys), std::end(kMapStateKeys),
                                        [&](const char *k) { return key == k; }) != std::end(kMapStateKeys);
        if (!known || !valid(key, value) || !cfg->set_pair(key + "=" + value, &err)) {
            log_warn("%s: \"%s\" left out", path.c_str(), trim(line).c_str());
            continue;
        }
        applied += (applied.empty() ? "" : ", ") + key + " " + value;
    }
    if (!applied.empty())
        log_info("map settings from %s: %s", path.c_str(), applied.c_str());
}

}  // namespace woc
