// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Robert Nisipeanu
#include "keys.h"

void define_keys(cld::Config *cfg)
{
    cfg->define("fifo_path", "/run/waze-on-cluster/alt.h264");
    cfg->define("carplay_group", "video");
    cfg->define("udp_port", "20557");
    cfg->define("avb_stream", "media_transport.avb_streaming.15");
    cfg->define("drm_device", "/dev/dri/renderD128");
    cfg->define("tex_size", "1088x480");
    cfg->define("src_crop", "");
    cfg->define("id8_tex_size", "1024x480");
    cfg->define("map_rect", "");
    cfg->define("dirty_threshold", "8");
    cfg->define("dirty_settle_ms", "1000");
    cfg->define("stall_ms", "6000");
    cfg->define("idle_ms", "60000");
    cfg->define("freeze_ms", "10000");
    cfg->define("freeze_min_fps", "3");
    cfg->define("blank_ms", "10000");
    cfg->define("alt_screen_port", "6031");
    cfg->define("alt_screen_uid", "13002");
    cfg->define("target_fps", "30");
    cfg->define("picture_fps", "30");
    cfg->define("pan_blocks", "1");
    cfg->define("map_updates", "1");
    cfg->define("tex_level_bits", "2");
    cfg->define("gpu_copy", "1");
    cfg->define("hosted_vpp_scale", "0");
    cfg->define("always_packed", "0");
    cfg->define("hide_bmw_guidance", "1");
    cfg->define("turn_card", "top");
    cfg->define("turn_card_alpha", "82");
    cfg->define("turn_card_arrow_col", "0");
    cfg->define("turn_card_text_col", "0");
    cfg->define("turn_card_top_x", "0");
    cfg->define("turn_card_top_y", "0");
    cfg->define("turn_card_bot_x", "0");
    cfg->define("turn_card_bot_y", "0");
    cfg->define("turn_card_state_file", "/var/opt/waze-on-cluster/state/turn-card.state.conf");
    /* The turn card's manoeuvres from the navigation's route box
     * (guidance_link.h); 0: the app's example only. */
    cfg->define("guidance", "1");
    /* The phone's own guidance from libwocpatch's hooks (guidance_hook.h);
     * "": none. */
    cfg->define("guidance_socket", "/run/waze-on-cluster/guidance.sock");
    cfg->define("state_file", "/var/opt/waze-on-cluster/state/waze-on-cluster.state.conf");
    cfg->define("map_state_file", "/var/opt/waze-on-cluster/map.state.conf");
    cfg->define("features_file", "/var/opt/waze-on-cluster/features.conf");
    cfg->define("cluster", "1");
    cfg->define("hud", "1");
    cfg->define("hud_nav_only", "0");
    cfg->define("hud_fps", "20");
    cfg->define("hud_width_pct", "65");
    cfg->define("hud_offset_x", "230");
    cfg->define("hud_offset_y", "0");
    cfg->define("hud_keep_shown", "0");
    cfg->define("hud_scale_down", "1");
    cfg->define("hud_round_corners", "1");
    cfg->define("hud_black_background", "1");
    cfg->define("hud_map_mode", "0");
    cfg->define("hud_trigger_m", "350");
    cfg->define("hud_zoom", "0");
    cfg->define("hud_zoom_pct", "150");
    cfg->define("hud_crop_left", "18");
    cfg->define("hud_crop_right", "0");
    cfg->define("hud_ceil_y", "0");
    cfg->define("hud_floor_y", "90");
    cfg->define("hud_card", "1");
    cfg->define("hud_show_arrow", "1");
    cfg->define("hud_show_road", "1");
    cfg->define("hud_show_eta", "1");
    cfg->define("hud_show_lanes", "1");
    cfg->define("hud_lanes_anchor", "0");
    cfg->define("hud_lanes_style", "1");
    cfg->define("hud_card_plate", "0");
    cfg->define("hud_card_size", "100");
    cfg->define("hud_card_x", "-80");
    cfg->define("hud_card_y", "20");
    cfg->define("hud_card_swap", "0");
    cfg->define("hud_arrow_size", "115");
    cfg->define("hud_arrow_x", "0");
    cfg->define("hud_arrow_y", "0");
    cfg->define("hud_road_size", "100");
    cfg->define("hud_road_x", "0");
    cfg->define("hud_road_y", "0");
    cfg->define("hud_eta_size", "100");
    cfg->define("hud_eta_x", "400");
    cfg->define("hud_eta_y", "340");
    cfg->define("hud_arrow_col", "0");
    cfg->define("hud_text_col", "0");
    cfg->define("hud_speed_arrow", "0"); /* deprecated no-op kept for map.state.conf upgrade compat */
    cfg->define("hud_speed_arrow_size", "100");
    cfg->define("hud_speed_arrow_x", "0");
    cfg->define("hud_speed_arrow_y", "0");
    cfg->define("hud_lanes", "0"); /* deprecated no-op kept for map.state.conf upgrade compat */
    cfg->define("hud_bg_mode", "2");
    cfg->define("hud_bg_fade", "100");
    cfg->define("hud_bg_cut", "165");
    cfg->define("hud_bg_detail", "100");
    cfg->define("hud_bg_green", "100");
    cfg->define("hud_bg_warm", "80");
    cfg->define("hud_bg_gain", "100");
    cfg->define("hud_bg_top", "16");
    cfg->define("hud_bg_bottom", "16");
    cfg->define("hud_bg_left", "24");
    cfg->define("hud_bg_right", "24");
    cfg->define("hud_bg_side", "12"); /* legacy compat */
    cfg->define("render_socket", "/dev/shm/cluster-render/render.sock");
    cfg->define("log_file", "/var/opt/waze-on-cluster/log/waze-on-cluster.log");
    cfg->define("log_file_kb", "512");
}
