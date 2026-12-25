/*
 * OBS Depth Capture - records a game's depth buffer as a second video in OBS.
 * Copyright (C) 2026  tjob
 *
 * Built on depth_recorder by xa1on (https://github.com/xa1on/depth_recorder).
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, see <https://www.gnu.org/licenses/>.
 */

// The "Depth Capture", "Normal Capture" and "Wire Capture" sources. Each shows
// one picture that depth_hook.dll makes inside the game (DX11), read straight
// from the GPU through a shared texture.

#include "depth-capture.h"
#include "hook-session.h"

#include <graphics/graphics.h>
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

constexpr ChannelInfo kInfo[kChannelCount] = {
    {"depth_capture_source", "Depth Capture", "depth"},
    {"normal_capture_source", "Normal Capture", "normal"},
    {"wire_capture_source", "Wire Capture", "wire"},
};

struct CaptureSource {
    obs_source_t* source = nullptr;
    Channel channel = Channel::Depth;

    gs_texture_t* tex = nullptr;
    LONG tex_seq = -1;
    uint32_t width = 0;
    uint32_t height = 0;

    obs_hotkey_id next_buffer_hotkey = OBS_INVALID_HOTKEY_ID;
};

std::mutex g_list_mutex;
std::vector<CaptureSource*> g_sources;  // in the order they were made

void destroy_texture(CaptureSource* cs) {
    if (cs->tex) {
        obs_enter_graphics();
        gs_texture_destroy(cs->tex);
        obs_leave_graphics();
    }
    cs->tex = nullptr;
    cs->width = cs->height = 0;
}

void set(volatile LONG& value, long long to) {
    InterlockedExchange(&value, static_cast<LONG>(to));
}

void push_settings(Channel channel, obs_data_t* s) {
    dr::SharedConfig* c = hook::config();
    if (!c) return;
    set(c->overlay_enabled, obs_data_get_bool(s, "overlay"));
    switch (channel) {
    case Channel::Depth:
        // Changing how depth is encoded would ruin a recording that is running
        if (!capture_output_active(channel)) set(c->depth_mode, obs_data_get_int(s, "format"));
        set(c->linearize, obs_data_get_bool(s, "linearize"));
        set(c->reversed_z, obs_data_get_bool(s, "reversed_z"));
        c->z_near = static_cast<float>(obs_data_get_double(s, "z_near"));
        c->z_far = static_cast<float>(obs_data_get_double(s, "z_far"));
        break;
    case Channel::Normal:
        set(c->normal_world_space, obs_data_get_int(s, "space"));
        set(c->normal_smooth, obs_data_get_bool(s, "smooth"));
        set(c->normal_flip_green, obs_data_get_bool(s, "flip_green"));
        set(c->normal_background, obs_data_get_int(s, "background"));
        c->normal_fov = static_cast<float>(obs_data_get_double(s, "fov"));
        break;
    case Channel::Wire: {
        set(c->wire_thickness, obs_data_get_int(s, "thickness"));
        set(c->wire_see_all, obs_data_get_bool(s, "see_all"));
        set(c->wire_color, obs_data_get_int(s, "color") | 0xFF000000LL);
        const long long rgb = obs_data_get_int(s, "background") & 0xFFFFFF;
        set(c->wire_background, obs_data_get_bool(s, "transparent") ? rgb : rgb | 0xFF000000LL);
        break;
    }
    }
}

// ---------------- the game, which all sources share ----------------

// "[Game.exe] Window title" -> "Game.exe" (older settings saved the label)
std::string clean_exe_setting(const char* raw) {
    std::string s = raw ? raw : "";
    if (!s.empty() && s[0] == '[') {
        const size_t end = s.find(']');
        if (end != std::string::npos) s = s.substr(1, end - 1);
    }
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

// Only one game can be captured at a time, so picking it in one source picks it
// in the others, and a new source starts with the one already in use
void sync_target(CaptureSource* cs, obs_data_t* settings) {
    std::string exe = clean_exe_setting(obs_data_get_string(settings, "target_exe"));
    if (exe.empty()) exe = hook::target();
    obs_data_set_string(settings, "target_exe", exe.c_str());
    if (exe.empty() || _stricmp(exe.c_str(), hook::target().c_str()) == 0) return;
    hook::set_target(exe);

    std::lock_guard lock(g_list_mutex);
    for (const CaptureSource* other : g_sources) {
        if (other == cs) continue;
        obs_data_t* s = obs_source_get_settings(other->source);
        obs_data_set_string(s, "target_exe", exe.c_str());
        obs_data_release(s);
    }
}

// ---------------- obs_source_info callbacks ----------------

void cs_update(void* data, obs_data_t* settings) {
    auto* cs = static_cast<CaptureSource*>(data);
    sync_target(cs, settings);
    push_settings(cs->channel, settings);
}

template <Channel channel>
void* cs_create(obs_data_t* settings, obs_source_t* source) {
    auto* cs = new CaptureSource();
    cs->source = source;
    cs->channel = channel;
    {
        std::lock_guard lock(g_list_mutex);
        for (const CaptureSource* other : g_sources) {
            if (other->channel == channel) {
                DC_LOG(LOG_WARNING, "more than one %s source; they share their settings", kInfo[static_cast<int>(channel)].name);
                break;
            }
        }
        g_sources.push_back(cs);
    }
    hook::add_user(channel);

    if (channel == Channel::Depth) {
        cs->next_buffer_hotkey = obs_hotkey_register_source(
            source, "DepthCapture.NextBuffer", "Depth Capture: next depth buffer",
            [](void*, obs_hotkey_id, obs_hotkey_t*, bool pressed) {
                if (pressed) hook::next_buffer();
            },
            cs);
    }
    cs_update(cs, settings);
    return cs;
}

void cs_destroy(void* data) {
    auto* cs = static_cast<CaptureSource*>(data);
    {
        std::lock_guard lock(g_list_mutex);
        std::erase(g_sources, cs);
    }
    if (cs->next_buffer_hotkey != OBS_INVALID_HOTKEY_ID) obs_hotkey_unregister(cs->next_buffer_hotkey);
    destroy_texture(cs);
    hook::remove_user(cs->channel);
    delete cs;
}

template <Channel channel>
void cs_defaults(obs_data_t* s) {
    obs_data_set_default_string(s, "target_exe", "");
    obs_data_set_default_bool(s, "overlay", false);
    obs_data_set_default_bool(s, "outputs_enabled", true);
    obs_data_set_default_int(s, "format", static_cast<int>(Format::H264));
    obs_data_set_default_int(s, "scale_mode", 1);
    obs_data_set_default_int(s, "cqp", 16);
    obs_data_set_default_int(s, "lossless_replay_mb", 2048);
    switch (channel) {
    case Channel::Depth:
        obs_data_set_default_double(s, "z_near", 0.1);
        obs_data_set_default_double(s, "z_far", 2000.0);
        obs_data_set_default_bool(s, "reversed_z", true);
        obs_data_set_default_bool(s, "linearize", true);
        break;
    case Channel::Normal:
        obs_data_set_default_int(s, "space", 0);
        obs_data_set_default_bool(s, "smooth", true);
        obs_data_set_default_bool(s, "flip_green", false);
        obs_data_set_default_int(s, "background", 0xFF000000);
        obs_data_set_default_double(s, "fov", 70.0);
        break;
    case Channel::Wire:
        obs_data_set_default_int(s, "color", 0xFFFFFFFF);
        obs_data_set_default_int(s, "thickness", 1);
        obs_data_set_default_bool(s, "see_all", false);
        obs_data_set_default_bool(s, "transparent", false);
        obs_data_set_default_int(s, "background", 0xFF000000);
        break;
    }
}

void fill_game_list(obs_property_t* list, const char* current) {
    obs_property_list_clear(list);
    bool have_current = false;
    for (const auto& [exe, label] : hook::list_games()) {
        obs_property_list_add_string(list, label.c_str(), exe.c_str());
        if (current && _stricmp(current, exe.c_str()) == 0) have_current = true;
    }
    if (current && *current && !have_current) {
        obs_property_list_insert_string(list, 0, (std::string("[") + current + "] (not running)").c_str(), current);
    }
}

void show(obs_properties_t* props, const char* name, bool visible) {
    if (obs_property_t* p = obs_properties_get(props, name)) obs_property_set_visible(p, visible);
}

bool on_format_changed(obs_properties_t* props, obs_property_t*, obs_data_t* s) {
    const auto format = static_cast<Format>(obs_data_get_int(s, "format"));
    const bool lossless = format == Format::Lossless;
    show(props, "cqp", !lossless);
    show(props, "lossless_replay_mb", lossless);
    // RGB24 is the depth buffer as it is, so these don't change it
    for (const char* name : {"z_near", "z_far", "reversed_z", "linearize"}) show(props, name, !lossless);
    show(props, "raw_note", lossless);
    return true;
}

bool on_transparent_changed(obs_properties_t* props, obs_property_t*, obs_data_t* s) {
    show(props, "background", !obs_data_get_bool(s, "transparent"));
    return true;
}

void add_format_list(obs_properties_t* props, Channel channel) {
    obs_property_t* p =
        obs_properties_add_list(props, "format", channel == Channel::Depth ? "Depth format" : "Video format",
                                OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    if (channel == Channel::Depth) {
        obs_property_list_add_int(p, "Gray8 (H.264)", static_cast<int>(Format::H264));
        obs_property_list_add_int(p, "ColorPhase (H.264, Lossy-Safe)", static_cast<int>(Format::ColorPhase));
        obs_property_list_add_int(p, "RGB24 Lossless (UtVideo MKV, 16.7M)", static_cast<int>(Format::Lossless));
    } else {
        obs_property_list_add_int(p, "H.264", static_cast<int>(Format::H264));
        obs_property_list_add_int(p, "RGB24 Lossless (UtVideo MKV)", static_cast<int>(Format::Lossless));
    }
    obs_property_set_modified_callback(p, on_format_changed);
}

obs_properties_t* cs_properties(void* data) {
    auto* cs = static_cast<CaptureSource*>(data);
    obs_properties_t* props = obs_properties_create();

    obs_property_t* list = obs_properties_add_list(props, "target_exe", "Game (the same for all capture sources)",
                                                   OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
    fill_game_list(list, hook::target().c_str());

    obs_properties_add_button(props, "refresh", "Refresh window list",
                              [](obs_properties_t* p, obs_property_t*, void*) -> bool {
                                  fill_game_list(obs_properties_get(p, "target_exe"), hook::target().c_str());
                                  return true;
                              });
    obs_properties_add_button(props, "reattach", "Hook again", [](obs_properties_t*, obs_property_t*, void*) -> bool {
        hook::hook_again();
        return false;
    });
    obs_properties_add_button(props, "next_buffer", "Next depth buffer (wrong image? press this)",
                              [](obs_properties_t*, obs_property_t*, void*) -> bool {
                                  hook::next_buffer();
                                  return false;
                              });

    switch (cs->channel) {
    case Channel::Depth:
        add_format_list(props, cs->channel);
        obs_properties_add_text(props, "raw_note",
                                "RGB24 is the game's own depth value in 24 bits, split over red (high), green and "
                                "blue (low). It looks like noise here; decode it in your editor. Set OBS's output "
                                "size to the game's size to keep every pixel.",
                                OBS_TEXT_INFO);
        obs_properties_add_float_slider(props, "z_near", "Z-Near", 0.01, 10.0, 0.01);
        obs_properties_add_float(props, "z_far", "Z-Far (raise if everything looks white)", 1.0, 100000.0, 50.0);
        obs_properties_add_bool(props, "reversed_z", "Reversed-Z (toggle if near/far look flipped)");
        obs_properties_add_bool(props, "linearize", "Linearize depth");
        break;
    case Channel::Normal: {
        obs_property_t* p = obs_properties_add_list(props, "space", "Directions", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
        obs_property_list_add_int(p, "Relative to the camera (red right, green up, blue to the camera)", 0);
        obs_property_list_add_int(p, "Relative to the world (Roblox only)", 1);
        obs_properties_add_bool(props, "smooth", "Smooth curved surfaces (Roblox only)");
        obs_properties_add_bool(props, "flip_green", "Flip green (DirectX style normals)");
        obs_properties_add_color(props, "background", "Background color");
        obs_properties_add_float(props, "fov", "Vertical field of view (other games; Roblox's is detected)", 10.0, 150.0, 1.0);
        add_format_list(props, cs->channel);
        break;
    }
    case Channel::Wire: {
        obs_properties_add_color(props, "color", "Line color");
        obs_properties_add_int_slider(props, "thickness", "Line thickness (pixels)", 1, 8, 1);
        obs_properties_add_bool(props, "see_all", "Show hidden lines too");
        obs_property_t* p = obs_properties_add_bool(props, "transparent", "Transparent background (black in the video file)");
        obs_property_set_modified_callback(p, on_transparent_changed);
        obs_properties_add_color(props, "background", "Background color");
        add_format_list(props, cs->channel);
        break;
    }
    }
    obs_properties_add_bool(props, "overlay",
                            "Show FPS marker in game (to see which view is hooked; turn OFF before recording)");

    obs_properties_add_bool(props, "outputs_enabled", "Save as a video with Replay Buffer and Recording");
    obs_property_t* sm =
        obs_properties_add_list(props, "scale_mode", "Fit to output", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(sm, "Stretch", 0);
    obs_property_list_add_int(sm, "Fit (keep aspect, bars)", 1);
    obs_property_list_add_int(sm, "Fill (keep aspect, crop)", 2);
    obs_properties_add_int_slider(props, "cqp", "Video quality (lower = better, bigger)", 1, 30, 1);
    obs_properties_add_int(props, "lossless_replay_mb", "Most memory for a lossless replay (MB)", 256, 65536, 256);

    std::string status = hook::status();
    if (capture_output_active(cs->channel)) status += "\nA new format is used once the current recording or replay buffer stops.";
    obs_properties_add_text(props, "status", status.c_str(), OBS_TEXT_INFO);
    return props;
}

void cs_tick(void* data, float) {
    auto* cs = static_cast<CaptureSource*>(data);
    hook::tick();

    const dr::SharedConfig* c = hook::config();
    if (!c) return;
    const LONG seq = c->shared_seq;
    if (seq == cs->tex_seq) return;
    cs->tex_seq = seq;
    destroy_texture(cs);
    const uint32_t handle = hook::texture_handle(cs->channel);
    if (!handle) return;
    obs_enter_graphics();
    cs->tex = gs_texture_open_shared(handle);
    if (cs->tex) {
        cs->width = gs_texture_get_width(cs->tex);
        cs->height = gs_texture_get_height(cs->tex);
    }
    obs_leave_graphics();
    if (!cs->tex) DC_LOG(LOG_WARNING, "could not open the shared %s texture", kInfo[static_cast<int>(cs->channel)].suffix);
}

void cs_render(void* data, gs_effect_t*) {
    auto* cs = static_cast<CaptureSource*>(data);
    if (cs->tex) obs_source_draw(cs->tex, 0, 0, 0, 0, false);
}

template <Channel channel>
obs_source_info make_info() {
    obs_source_info info{};
    info.id = kInfo[static_cast<int>(channel)].source_id;
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_DO_NOT_DUPLICATE;
    info.get_name = [](void*) { return kInfo[static_cast<int>(channel)].name; };
    info.create = cs_create<channel>;
    info.destroy = cs_destroy;
    info.update = cs_update;
    info.get_defaults = cs_defaults<channel>;
    info.get_properties = cs_properties;
    info.video_tick = cs_tick;
    info.video_render = cs_render;
    info.get_width = [](void* data) { return static_cast<CaptureSource*>(data)->width; };
    info.get_height = [](void* data) { return static_cast<CaptureSource*>(data)->height; };
    info.icon_type = OBS_ICON_TYPE_GAME_CAPTURE;
    return info;
}

obs_source_info g_infos[kChannelCount] = {make_info<Channel::Depth>(), make_info<Channel::Normal>(),
                                          make_info<Channel::Wire>()};

} // namespace

const ChannelInfo& channel_info(Channel channel) {
    return kInfo[static_cast<int>(channel)];
}

void capture_sources_register() {
    for (auto& info : g_infos) obs_register_source(&info);
}

obs_source_t* capture_source_get_active(Channel channel) {
    std::lock_guard lock(g_list_mutex);
    for (auto it = g_sources.rbegin(); it != g_sources.rend(); ++it) {
        if ((*it)->channel != channel) continue;
        if (obs_source_t* ref = obs_source_get_ref((*it)->source)) return ref;
    }
    return nullptr;
}

void capture_sources_refresh() {
    for (const Channel channel : kAllChannels) {
        obs_source_t* source = capture_source_get_active(channel);
        if (!source) continue;
        obs_data_t* s = obs_source_get_settings(source);
        push_settings(channel, s);
        obs_data_release(s);
        obs_source_release(source);
    }
}
