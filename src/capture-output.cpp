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

// Our outputs: for every kind of capture source ("track"), a second Replay Buffer
// and Recording that run alongside OBS's own, render only that source, and save
// "<same name>_depth.<ext>" (or _normal, _wire).

#include "depth-capture.h"

#include <graphics/vec2.h>
#include <obs-frontend-api.h>
#include <util/config-file.h>
#include <util/platform.h>

#include <windows.h>
#include <shlobj.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>

namespace fs = std::filesystem;

namespace {

struct Track {
    Channel channel = Channel::Depth;
    bool lossless = false;
    int lossless_replay_mb = 0;

    obs_scene_t* scene = nullptr;
    obs_view_t* view = nullptr;
    video_t* video = nullptr;
    obs_encoder_t* venc = nullptr;
    obs_encoder_t* aenc = nullptr;
    obs_output_t* replay = nullptr;
    obs_output_t* record = nullptr;

    std::atomic<bool> in_use{false};

    std::string replay_path;        // last replay saved, until it is renamed (g_save_mutex)
    std::string record_temp_path;   // where the recording is being written (g_record_path_mutex)
    std::string record_final_path;  // what to call it once finished (g_record_path_mutex)
    std::string unsynced_path;      // of a recording that has its real name already (g_record_path_mutex)

    const ChannelInfo& info() const { return channel_info(channel); }
};

Track g_tracks[kChannelCount];

// Frame-exact start
struct SyncGroup {
    bool replay = false;  // for the replay buffers; else for the recordings
    obs_encoder_group_t* group = nullptr;
    obs_encoder_t* main_venc = nullptr;
    obs_encoder_t* trigger_enc = nullptr;
    obs_output_t* trigger = nullptr;
};
SyncGroup g;

std::mutex g_save_mutex;
std::string g_main_replay_path;  // last file saved by OBS's own replay buffer
bool g_combined_save = false;    // our hotkey was pressed; OBS's own replay is on its way
std::chrono::steady_clock::time_point g_combined_save_time{};
obs_hotkey_id g_save_hotkey = OBS_INVALID_HOTKEY_ID;

enum class Sync { Idle, WaitingForMain, Releasing, Released };
std::mutex g_sync_mutex;  // guards g_sync, g_sync_time and g.trigger
Sync g_sync = Sync::Idle;
float g_sync_time = 0.0f;
int g_sync_ticks = 0;

std::mutex g_record_path_mutex;
std::atomic<bool> g_cleanup_wanted{false};
std::atomic<bool> g_joined_early{false};  // see join_running_encoders()

fs::path u8path(const std::string& s) {
    return fs::path(std::u8string(s.begin(), s.end()));
}

std::string path_u8(const fs::path& p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

// The encoder OBS records with. Before the first recording it isn't attached to
// the output yet, so fall back to the names OBS gives them.
obs_encoder_t* find_main_encoder() {
    obs_encoder_t* enc = nullptr;
    if (obs_output_t* main = obs_frontend_get_recording_output()) {
        enc = obs_encoder_get_ref(obs_output_get_video_encoder(main));
        obs_output_release(main);
    }
    for (const char* name : {"advanced_video_recording", "simple_video_recording", "advanced_video_stream",
                             "simple_video_stream"}) {
        if (enc) break;
        enc = obs_get_encoder_by_name(name);
    }
    return enc;
}

struct MainEncoder {
    bool gpu = true;
    // NVENC begins with a new keyframe when OBS starts another output with it,
    // unless its quality is constant
    bool restarts = false;
    int keyframe_interval = 0;  // seconds; 0 is OBS's "auto", 250 frames
};

MainEncoder describe_main_encoder() {
    MainEncoder m;
    obs_encoder_t* enc = find_main_encoder();
    if (!enc) return m;
    const char* id = obs_encoder_get_id(enc);
    m.gpu = (obs_get_encoder_caps(id) & OBS_ENCODER_CAP_PASS_TEXTURE) != 0;
    obs_data_t* s = obs_encoder_get_settings(enc);
    const char* rate_control = obs_data_get_string(s, "rate_control");
    m.restarts = strstr(id, "nvenc") && _stricmp(rate_control, "CQP") != 0 && _stricmp(rate_control, "lossless") != 0;
    m.keyframe_interval = static_cast<int>(obs_data_get_int(s, "keyint_sec"));
    obs_data_release(s);
    obs_encoder_release(enc);
    return m;
}

// OBS hands frames to CPU encoders (x264) one frame later than to GPU ones, so
// ours have to use the same kind as the main recording to show the same moment.
const char* pick_video_encoder(bool gpu) {
    static const char* gpu_ids[] = {"obs_nvenc_h264_tex", "jim_nvenc", "ffmpeg_nvenc", "obs_x264"};
    static const char* cpu_ids[] = {"obs_nvenc_h264_soft", "ffmpeg_nvenc", "obs_x264", "obs_x264"};
    for (const char* id : gpu ? gpu_ids : cpu_ids) {
        if (obs_get_encoder_codec(id)) return id;
    }
    return "obs_x264";
}

bool record_active(const Track& t) {
    return t.record && obs_output_active(t.record);
}

bool track_active(const Track& t) {
    return record_active(t) || (t.replay && obs_output_active(t.replay));
}

bool any_record_active() {
    for (const Track& t : g_tracks) {
        if (record_active(t)) return true;
    }
    return false;
}

bool any_track_active() {
    for (const Track& t : g_tracks) {
        if (track_active(t)) return true;
    }
    return false;
}

void force_stop_all() {
    for (Track& t : g_tracks) {
        for (obs_output_t* output : {t.replay, t.record}) {
            if (output && obs_output_active(output)) obs_output_force_stop(output);
        }
    }
}

// Forget the group. If its encoders are running OBS frees it when they stop.
void drop_sync_group() {
    std::lock_guard lock(g_sync_mutex);
    g_sync = Sync::Idle;
    if (g.trigger) {
        obs_output_force_stop(g.trigger);
        obs_output_release(g.trigger);
        g.trigger = nullptr;
    }
    if (g.group) {
        obs_encoder_group_destroy(g.group);
        g.group = nullptr;
    }
    if (g.trigger_enc) {
        obs_encoder_release(g.trigger_enc);
        g.trigger_enc = nullptr;
    }
    if (g.main_venc) {
        obs_encoder_release(g.main_venc);
        g.main_venc = nullptr;
    }
}

void release_outputs(Track& t) {
    for (obs_output_t** output : {&t.replay, &t.record}) {
        if (!*output) continue;
        obs_output_stop(*output);
        obs_output_release(*output);
        *output = nullptr;
    }
}

void teardown_track(Track& t) {
    release_outputs(t);
    for (obs_encoder_t** encoder : {&t.venc, &t.aenc}) {
        if (*encoder) obs_encoder_release(*encoder);
        *encoder = nullptr;
    }
    if (t.view) {
        obs_view_remove(t.view);
        obs_view_set_source(t.view, 0, nullptr);
        obs_view_destroy(t.view);
        t.view = nullptr;
        t.video = nullptr;
    }
    if (t.scene) {
        obs_scene_release(t.scene);
        t.scene = nullptr;
    }
    t.in_use = false;
}

void teardown_all() {
    for (Track& t : g_tracks) release_outputs(t);
    drop_sync_group();
    for (Track& t : g_tracks) teardown_track(t);
    capture_sources_refresh();
}

// Returns false if something is still running
bool teardown_if_idle() {
    if (any_track_active()) return false;
    teardown_all();
    return true;
}

obs_encoder_t* create_h264_encoder(const std::string& name, const MainEncoder& main, int quality,
                                   int keyframe_interval) {
    const char* id = pick_video_encoder(main.gpu);
    obs_data_t* s = obs_data_create();
    if (strcmp(id, "obs_x264") == 0) {
        obs_data_set_string(s, "rate_control", "CRF");
        obs_data_set_int(s, "crf", quality);
        obs_data_set_string(s, "preset", "veryfast");
        obs_data_set_string(s, "x264opts", "scenecut=0");  // keyframes only when we say so
    } else {
        if (main.restarts && strncmp(id, "obs_nvenc", 9) == 0) {
            // Constant quality too, but of the kind that restarts like the main one
            obs_data_set_string(s, "rate_control", "CQVBR");
            obs_data_set_int(s, "target_quality", quality);
            obs_data_set_int(s, "max_bitrate", 240000);
        } else {
            obs_data_set_string(s, "rate_control", "CQP");
            obs_data_set_int(s, "cqp", quality);
        }
        obs_data_set_string(s, "preset2", "p4");
        obs_data_set_string(s, "multipass", "disabled");
        obs_data_set_string(s, "profile", "high");
    }
    obs_data_set_int(s, "keyint_sec", keyframe_interval);
    obs_encoder_t* encoder = obs_video_encoder_create(id, name.c_str(), s, nullptr);
    obs_data_release(s);
    return encoder;
}

// Returns false if there is no such source, or it isn't meant to be saved.
//
// Replays are cut at keyframes, and so is the start of a recording made while
// the replay buffer runs, as the two share an encoder. So with `for_replay`, ours
// get their keyframes on the same frames as the main encoder.
bool ensure_track(Track& t, bool for_replay) {
    obs_source_t* src = capture_source_get_active(t.channel);
    if (!src) return false;
    obs_data_t* ss = obs_source_get_settings(src);
    const bool enabled = obs_data_get_bool(ss, "outputs_enabled");
    const auto format = static_cast<Format>(obs_data_get_int(ss, "format"));
    const int scale_mode = static_cast<int>(obs_data_get_int(ss, "scale_mode"));
    const int quality = static_cast<int>(obs_data_get_int(ss, "cqp"));
    const int lossless_replay_mb = static_cast<int>(obs_data_get_int(ss, "lossless_replay_mb"));
    obs_data_release(ss);

    // Same size and frame rate as OBS's own output, so the two line up 1:1
    obs_video_info ovi{};
    if (!enabled || (t.video && track_active(t)) || !obs_get_video_info(&ovi)) {
        obs_source_release(src);
        return enabled && t.video;
    }
    teardown_track(t);  // made with older settings
    t.in_use = true;
    t.lossless = format == Format::Lossless;
    t.lossless_replay_mb = lossless_replay_mb;

    const uint32_t w = ovi.output_width & ~1u;
    const uint32_t h = ovi.output_height & ~1u;
    ovi.base_width = ovi.output_width = w;
    ovi.base_height = ovi.output_height = h;
    if (t.lossless) {
        ovi.output_format = VIDEO_FORMAT_BGRA;
        ovi.colorspace = VIDEO_CS_SRGB;
        ovi.range = VIDEO_RANGE_FULL;
    }

    const std::string name = t.info().name;
    t.scene = obs_scene_create_private((name + " (internal)").c_str());
    obs_sceneitem_t* item = obs_scene_add(t.scene, src);
    obs_source_release(src);
    if (item) {
        obs_bounds_type bt = OBS_BOUNDS_STRETCH;
        if (scale_mode == 1) bt = OBS_BOUNDS_SCALE_INNER;
        if (scale_mode == 2) bt = OBS_BOUNDS_SCALE_OUTER;
        vec2 pos{};
        vec2 bounds{};
        vec2_set(&bounds, static_cast<float>(w), static_cast<float>(h));
        obs_sceneitem_set_pos(item, &pos);
        obs_sceneitem_set_alignment(item, OBS_ALIGN_TOP | OBS_ALIGN_LEFT);
        obs_sceneitem_set_bounds_type(item, bt);
        obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
        obs_sceneitem_set_bounds(item, &bounds);
        // These depth formats spread one number over three colors, so a blend of
        // two pixels means something else entirely
        const bool encoded = t.channel == Channel::Depth && format != Format::H264;
        if (encoded) obs_sceneitem_set_scale_filter(item, OBS_SCALE_POINT);
    }

    t.view = obs_view_create();
    obs_view_set_source(t.view, 0, obs_scene_get_source(t.scene));
    t.video = obs_view_add2(t.view, &ovi);
    if (!t.video) {
        DC_LOG(LOG_ERROR, "%s: could not create the video mix", name.c_str());
        teardown_track(t);
        return false;
    }

    const MainEncoder main = describe_main_encoder();
    const int interval = for_replay ? main.keyframe_interval : 1;
    if (t.lossless) {
        LosslessOptions options;
        options.match_gpu = main.gpu;
        options.restart_on_update = main.restarts;
        if (for_replay) {
            options.keyframe_interval =
                interval > 0 ? static_cast<int>(int64_t{interval} * ovi.fps_num / ovi.fps_den) : 250;
        }
        t.venc = lossless_encoder_create((name + " video").c_str(), options);
    } else {
        t.venc = create_h264_encoder(name + " video", main, quality, interval);
    }

    // Game audio goes in too: handy for lining the clips up in an editor
    obs_data_t* as = obs_data_create();
    obs_data_set_int(as, "bitrate", 160);
    t.aenc = obs_audio_encoder_create("ffmpeg_aac", (name + " audio").c_str(), as, 0, nullptr);
    obs_data_release(as);

    if (!t.venc || !t.aenc) {
        DC_LOG(LOG_ERROR, "%s: could not create the encoders", name.c_str());
        teardown_track(t);
        return false;
    }
    obs_encoder_set_video(t.venc, t.video);
    obs_encoder_set_audio(t.aenc, obs_get_audio());
    DC_LOG(LOG_INFO, "%s: %ux%u, format %d, encoder %s, quality %d", name.c_str(), w, h, static_cast<int>(format),
           obs_encoder_get_id(t.venc), quality);
    return true;
}

// ---------------- replay buffers ----------------

// Rename our replays to "<main replay name>_depth.<ext>" once both files exist.
// Call with g_save_mutex held.
void rename_saved_replays() {
    if (g_main_replay_path.empty()) return;
    const fs::path main_p = u8path(g_main_replay_path);
    for (Track& t : g_tracks) {
        if (t.replay_path.empty()) continue;
        const fs::path ours = u8path(t.replay_path);
        fs::path target = main_p.parent_path() / main_p.stem();
        target += std::string("_") + t.info().suffix;
        target += ours.extension();
        std::error_code ec;
        fs::rename(ours, target, ec);
        if (ec) {
            DC_LOG(LOG_WARNING, "could not rename %s: %s", t.replay_path.c_str(), ec.message().c_str());
        } else {
            DC_LOG(LOG_INFO, "saved replay: %s", path_u8(target).c_str());
        }
        t.replay_path.clear();
    }
}

void on_replay_saved(void* data, calldata_t*) {
    Track& t = *static_cast<Track*>(data);
    if (!t.replay) return;
    calldata_t cd{};
    proc_handler_call(obs_output_get_proc_handler(t.replay), "get_last_replay", &cd);
    const char* path = calldata_string(&cd, "path");
    std::lock_guard lock(g_save_mutex);
    t.replay_path = path ? path : "";
    calldata_free(&cd);
    if (t.lossless && !t.replay_path.empty()) lossless_remove_color_tags(t.replay_path);
    rename_saved_replays();
}

void save_replays() {
    for (Track& t : g_tracks) {
        if (!t.replay || !obs_output_active(t.replay)) continue;
        calldata_t cd{};
        proc_handler_call(obs_output_get_proc_handler(t.replay), "save", &cd);
        calldata_free(&cd);
    }
}

// The settings of OBS's own replay buffer, with our names. Before it has been
// started the length and size aren't in there yet, so they come from the profile.
obs_data_t* replay_settings(const Track& t) {
    obs_output_t* main = obs_frontend_get_replay_buffer_output();
    obs_data_t* ms = main ? obs_output_get_settings(main) : obs_data_create();
    if (main) obs_output_release(main);
    std::string dir = obs_data_get_string(ms, "directory");
    std::string ext = obs_data_get_string(ms, "extension");
    std::string fmt = obs_data_get_string(ms, "format");
    obs_data_release(ms);

    if (dir.empty()) {
        PWSTR videos = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &videos)) && videos) {
            dir = path_u8(fs::path(videos));
        }
        CoTaskMemFree(videos);
    }
    if (ext.empty() || t.lossless) ext = "mkv";
    if (fmt.empty()) fmt = "Replay %CCYY-%MM-%DD %hh-%mm-%ss";
    fmt += std::string("_") + t.info().suffix;

    config_t* cfg = obs_frontend_get_profile_config();
    const char* mode = cfg ? config_get_string(cfg, "Output", "Mode") : nullptr;
    const char* section = mode && _stricmp(mode, "Advanced") == 0 ? "AdvOut" : "SimpleOutput";
    int64_t max_time = cfg ? config_get_int(cfg, section, "RecRBTime") : 0;
    int64_t max_size = t.lossless ? t.lossless_replay_mb : cfg ? config_get_int(cfg, section, "RecRBSize") : 0;
    if (max_time <= 0) max_time = 30;
    if (max_size <= 0) max_size = 512;

    obs_data_t* s = obs_data_create();
    obs_data_set_string(s, "directory", dir.c_str());
    obs_data_set_string(s, "format", fmt.c_str());
    obs_data_set_string(s, "extension", ext.c_str());
    obs_data_set_bool(s, "allow_spaces", true);
    obs_data_set_int(s, "max_time_sec", max_time);
    obs_data_set_int(s, "max_size_mb", max_size);
    return s;
}

bool start_replay_output(Track& t) {
    obs_data_t* s = replay_settings(t);
    if (!t.replay) {
        t.replay = obs_output_create("replay_buffer", (std::string(t.info().name) + " replay").c_str(), s, nullptr);
        if (t.replay) signal_handler_connect(obs_output_get_signal_handler(t.replay), "saved", on_replay_saved, &t);
    } else {
        obs_output_update(t.replay, s);
    }
    const long long max_time = obs_data_get_int(s, "max_time_sec");
    const long long max_size = obs_data_get_int(s, "max_size_mb");
    obs_data_release(s);
    if (!t.replay) return false;

    obs_output_set_video_encoder(t.replay, t.venc);
    obs_output_set_audio_encoder(t.replay, t.aenc, 0);
    if (!obs_output_start(t.replay)) {
        DC_LOG(LOG_ERROR, "%s: replay buffer failed to start: %s", t.info().name, obs_output_get_last_error(t.replay));
        return false;
    }
    DC_LOG(LOG_INFO, "%s: replay buffer started (%lld s, %lld MB)", t.info().name, max_time, max_size);
    return true;
}

// ---------------- recordings ----------------

// While OBS's encoder is still in our group it can't start again: it would wait
// for a release that has already happened. The group is gone once all of ours
// have had their last frames, so give them a moment. Call before OBS starts an
// output.
void release_idle_group() {
    if (!g.group) return;
    {
        std::lock_guard lock(g_sync_mutex);
        if (g_sync == Sync::WaitingForMain) return;
    }
    if (obs_encoder_active(g.main_venc)) return;  // in use
    for (int i = 0; i < 150 && any_track_active(); ++i) os_sleep_ms(10);
    if (any_track_active()) {
        DC_LOG(LOG_WARNING, "the last recording is still being written; cutting it short");
        force_stop_all();
    }
    teardown_all();
}

// Frees everything as soon as the last output has finished
void cleanup(void*) {
    {
        std::lock_guard lock(g_sync_mutex);
        if (g_sync == Sync::WaitingForMain) return;
    }
    // With only the replay buffer left there is nothing to do until it stops
    if (any_record_active()) return;
    if (teardown_if_idle() || obs_frontend_replay_buffer_active()) g_cleanup_wanted = false;
}

// A recording of ours has finished and its file is closed
void on_record_stopped(void* data, calldata_t*) {
    Track& t = *static_cast<Track*>(data);
    g_cleanup_wanted = true;
    std::lock_guard lock(g_record_path_mutex);
    const std::string written = t.unsynced_path.empty() ? t.record_temp_path : t.unsynced_path;
    if (t.lossless && !written.empty()) lossless_remove_color_tags(written);
    t.unsynced_path.clear();
    if (t.record_temp_path.empty()) return;
    std::error_code ec;
    if (t.record_final_path.empty()) {
        fs::remove(u8path(t.record_temp_path), ec);  // the main recording never started
    } else {
        fs::rename(u8path(t.record_temp_path), u8path(t.record_final_path), ec);
        if (ec) {
            DC_LOG(LOG_WARNING, "could not rename %s: %s", t.record_temp_path.c_str(), ec.message().c_str());
        } else {
            DC_LOG(LOG_INFO, "saved recording: %s", t.record_final_path.c_str());
        }
    }
    t.record_temp_path.clear();
    t.record_final_path.clear();
}

bool start_record_output(Track& t, const std::string& path) {
    obs_data_t* s = obs_data_create();
    obs_data_set_string(s, "path", path.c_str());
    if (!t.record) {
        t.record = obs_output_create("ffmpeg_muxer", (std::string(t.info().name) + " recording").c_str(), s, nullptr);
        if (t.record) signal_handler_connect(obs_output_get_signal_handler(t.record), "stop", on_record_stopped, &t);
    } else {
        obs_output_update(t.record, s);
    }
    obs_data_release(s);
    if (!t.record) return false;

    obs_output_set_video_encoder(t.record, t.venc);
    obs_output_set_audio_encoder(t.record, t.aenc, 0);
    if (!obs_output_start(t.record)) {
        DC_LOG(LOG_ERROR, "%s: recording failed to start: %s", t.info().name, obs_output_get_last_error(t.record));
        return false;
    }
    return true;
}

// Temporary name: the real one isn't known until the main recording starts
std::string make_temp_record_path(const Track& t) {
    char* dir = obs_frontend_get_current_record_output_path();
    if (!dir || !*dir) {
        bfree(dir);
        return {};
    }
    config_t* cfg = obs_frontend_get_profile_config();
    const char* mode = cfg ? config_get_string(cfg, "Output", "Mode") : nullptr;
    const bool advanced = mode && _stricmp(mode, "Advanced") == 0;
    const char* fmt = cfg ? config_get_string(cfg, advanced ? "AdvOut" : "SimpleOutput", "RecFormat2") : nullptr;
    const std::string format = fmt ? fmt : "";
    const char* ext = "mkv";
    if (format.find("mp4") != std::string::npos) ext = "mp4";
    if (format.find("mov") != std::string::npos) ext = "mov";
    if (t.lossless) ext = "mkv";
    const std::string pattern = std::string(t.info().name) + " in progress %CCYY-%MM-%DD %hh-%mm-%ss";
    char* name = os_generate_formatted_filename(ext, true, pattern.c_str());
    const std::string path = std::string(dir) + "/" + name;
    bfree(name);
    bfree(dir);
    return path;
}

void clear_record_paths() {
    std::lock_guard lock(g_record_path_mutex);
    for (Track& t : g_tracks) {
        t.record_temp_path.clear();
        t.record_final_path.clear();
    }
}

// ---------------- starting on the same frame ----------------

bool set_temp_record_path(Track& t) {
    std::lock_guard lock(g_record_path_mutex);
    t.record_temp_path = make_temp_record_path(t);
    t.record_final_path.clear();
    return !t.record_temp_path.empty();
}

// The replay buffer is running, so the encoders are too, with their keyframes on
// the same frames. A recording begins at the next keyframe, which can come right
// after OBS starts its own, so ours have to be waiting for it by then.
void join_running_encoders() {
    for (Track& t : g_tracks) {
        if (!t.venc || !obs_encoder_active(t.venc) || !ensure_track(t, true)) continue;
        if (set_temp_record_path(t) && start_record_output(t, t.record_temp_path)) g_joined_early = true;
    }
}

// Make our recordings (or replay buffers) begin on the same frame as OBS's own.
//
// OBS starts all encoders of a group on one frame, once every one of them is
// running. Ours start here, before the main one, so if one can't start the main
// one is never made to wait. An encoder that joins while the group is being
// released can miss its first frame and then never start, so the group has one
// more member that does nothing (depth-trigger.cpp). It starts a few frames
// after the others are up, and that is what releases them.
void prepare_synced_start(bool replay) {
    release_idle_group();
    if (any_record_active()) return;
    teardown_if_idle();

    obs_encoder_t* main_enc = find_main_encoder();
    if (!main_enc) return;
    bool busy = obs_encoder_active(main_enc);
    for (const Track& t : g_tracks) busy |= t.venc && obs_encoder_active(t.venc);
    if (busy) {
        DC_LOG(LOG_INFO, "encoder already in use; ours start at its next keyframe");
        obs_encoder_release(main_enc);
        if (!replay) join_running_encoders();
        return;
    }

    bool any = false;
    bool ok = true;
    for (Track& t : g_tracks) {
        if (!ensure_track(t, replay)) continue;
        any = true;
        if (!g.group) {
            g.trigger = depth_trigger_create(t.video, &g.trigger_enc);
            g.group = g.trigger ? obs_encoder_group_create() : nullptr;
            ok = g.group && obs_encoder_set_group(g.trigger_enc, g.group);
        }
        ok = ok && obs_encoder_set_group(t.venc, g.group) && (replay || set_temp_record_path(t));
        if (!ok) break;
    }
    if (!any) {
        DC_LOG(LOG_INFO, "no capture source to save in this scene collection");
        obs_encoder_release(main_enc);
        return;
    }
    // Members can't be added once one has started. If one of ours then fails to
    // start, the main one hasn't yet, and tearing down frees it right away.
    ok = ok && obs_encoder_set_group(main_enc, g.group);
    for (Track& t : g_tracks) {
        if (ok && t.venc) ok = replay ? start_replay_output(t) : start_record_output(t, t.record_temp_path);
    }
    if (ok) {
        g.main_venc = obs_encoder_get_ref(main_enc);
        g.replay = replay;
        std::lock_guard lock(g_sync_mutex);
        g_sync = Sync::WaitingForMain;
        g_sync_time = 0.0f;
    } else {
        DC_LOG(LOG_WARNING, "could not set up a synced start; ours may start a few frames off");
        teardown_all();
        clear_record_paths();
    }
    obs_encoder_release(main_enc);
}

// OBS's own output has started. Returns true if ours are starting with it, false
// if they have to be started now.
bool release_synced_start(bool replay, obs_output_t* main) {
    {
        std::lock_guard lock(g_sync_mutex);
        if (g_sync != Sync::WaitingForMain || g.replay != replay) return false;
        if (obs_output_get_video_encoder(main) == g.main_venc) {
            g_sync = Sync::Releasing;
            g_sync_ticks = 0;
            return true;
        }
    }
    DC_LOG(LOG_WARNING, "OBS used a different encoder than expected; restarting ours unsynced");
    force_stop_all();
    teardown_all();
    return false;
}

void cancel_synced_start(void*) {
    {
        std::lock_guard lock(g_sync_mutex);
        if (g_sync != Sync::WaitingForMain) return;
    }
    if (g.replay ? obs_frontend_replay_buffer_active() : obs_frontend_recording_active()) return;
    DC_LOG(LOG_INFO, "OBS's own output didn't start; ours are cancelled");
    force_stop_all();
    teardown_all();
}

void cancel_joined_records(void*) {
    if (!g_joined_early || obs_frontend_recording_active()) return;
    g_joined_early = false;
    DC_LOG(LOG_INFO, "OBS's own recording didn't start; ours are cancelled");
    for (Track& t : g_tracks) {
        if (record_active(t)) obs_output_force_stop(t.record);
    }
}

// Runs on the graphics thread once per frame
void sync_tick(void*, float seconds) {
    if (g_cleanup_wanted) {
        static int ticks = 0;
        if (++ticks % 10 == 0) obs_queue_task(OBS_TASK_UI, cleanup, nullptr, false);
    }
    static float joined_time = 0.0f;
    joined_time = g_joined_early ? joined_time + seconds : 0.0f;
    if (joined_time > 5.0f) {
        joined_time = 0.0f;
        obs_queue_task(OBS_TASK_UI, cancel_joined_records, nullptr, false);
    }
    std::lock_guard lock(g_sync_mutex);
    if (g_sync == Sync::WaitingForMain) {
        g_sync_time += seconds;
        if (g_sync_time > 5.0f) {
            g_sync_time = 0.0f;
            obs_queue_task(OBS_TASK_UI, cancel_synced_start, nullptr, false);
        }
    } else if (g_sync == Sync::Releasing && ++g_sync_ticks > 2) {
        g_sync = Sync::Released;
        g_sync_ticks = 0;
        if (!obs_output_start(g.trigger)) {
            DC_LOG(LOG_ERROR, "start trigger failed: %s", obs_output_get_last_error(g.trigger));
        }
    } else if (g_sync == Sync::Released && ++g_sync_ticks > 10) {
        g_sync = Sync::Idle;  // all are running; the trigger has done its job
        obs_output_stop(g.trigger);
    }
}

void stop_record_outputs() {
    for (Track& t : g_tracks) {
        if (t.record) obs_output_stop(t.record);
    }
}

void pause_records(bool pause) {
    for (Track& t : g_tracks) {
        if (t.record) obs_output_pause(t.record, pause);
    }
}

// OBS sends this right before it takes the time that ends its recording. Ending
// ours at the same moment makes all files stop on the same frame.
void on_main_record_stopping(void*, calldata_t*) {
    stop_record_outputs();
}

void on_main_record_started() {
    obs_output_t* main = obs_frontend_get_recording_output();
    if (!main) return;
    obs_data_t* ms = obs_output_get_settings(main);
    std::string path = obs_data_get_string(ms, "path");
    if (path.empty()) path = obs_data_get_string(ms, "url");
    obs_data_release(ms);
    signal_handler_connect(obs_output_get_signal_handler(main), "stopping", on_main_record_stopping, nullptr);
    g_joined_early = false;
    if (path.empty()) {
        // Ours are thrown away when it stops, as they have no name
        DC_LOG(LOG_WARNING, "could not read the recording path; only OBS's own recording is saved");
        release_synced_start(false, main);
        obs_output_release(main);
        return;
    }

    const fs::path mp = u8path(path);
    std::string main_ext = path_u8(mp.extension());
    if (main_ext != ".mkv" && main_ext != ".mp4" && main_ext != ".mov") main_ext = ".mkv";
    const auto final_path = [&](const Track& t) {
        fs::path out = mp.parent_path() / mp.stem();
        out += std::string("_") + t.info().suffix;
        out += t.lossless ? ".mkv" : main_ext;
        return path_u8(out);
    };

    const bool synced = release_synced_start(false, main);
    for (Track& t : g_tracks) {
        const std::string out = final_path(t);
        if (record_active(t)) {
            std::lock_guard lock(g_record_path_mutex);
            if (!t.record_temp_path.empty()) t.record_final_path = out;
            DC_LOG(LOG_INFO, "recording (synced start): %s", out.c_str());
        } else if (!synced && ensure_track(t, false)) {
            {
                std::lock_guard lock(g_record_path_mutex);
                t.unsynced_path = out;
            }
            if (start_record_output(t, out)) DC_LOG(LOG_INFO, "recording: %s", out.c_str());
        }
    }
    obs_output_release(main);
}

void on_main_replay_started() {
    obs_output_t* main = obs_frontend_get_replay_buffer_output();
    if (!main) return;
    const bool synced = release_synced_start(true, main);
    obs_output_release(main);
    for (Track& t : g_tracks) {
        if (synced && t.replay) {
            // Only now are the folder and file name known
            obs_data_t* s = replay_settings(t);
            obs_output_update(t.replay, s);
            obs_data_release(s);
        } else if (!synced && !(t.replay && obs_output_active(t.replay)) && ensure_track(t, true)) {
            start_replay_output(t);
        }
    }
}

void on_main_record_stopped() {
    if (obs_output_t* main = obs_frontend_get_recording_output()) {
        signal_handler_disconnect(obs_output_get_signal_handler(main), "stopping", on_main_record_stopping, nullptr);
        obs_output_release(main);
    }
    // Normally they are ending already; this is for when OBS's stopped by itself
    stop_record_outputs();
    g_cleanup_wanted = true;
}

// ---------------- OBS events ----------------

void on_main_replay_saved() {
    char* last = obs_frontend_get_last_replay();
    bool save_ours = true;
    {
        std::lock_guard lock(g_save_mutex);
        g_main_replay_path = last ? last : "";
        // OBS's own Save Replay needs ours too; our hotkey has done so already
        if (g_combined_save) {
            save_ours = std::chrono::steady_clock::now() - g_combined_save_time > std::chrono::seconds(10);
        }
        g_combined_save = false;
        if (save_ours) {
            for (Track& t : g_tracks) t.replay_path.clear();
        }
        rename_saved_replays();
    }
    bfree(last);
    if (save_ours) save_replays();
}

void on_frontend_event(enum obs_frontend_event event, void*) {
    switch (event) {
    case OBS_FRONTEND_EVENT_STREAMING_STARTING:
        release_idle_group();
        break;
    case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STARTING:
        prepare_synced_start(true);
        break;
    case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STARTED:
        on_main_replay_started();
        break;
    case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STOPPED:
        for (Track& t : g_tracks) {
            if (t.replay) obs_output_stop(t.replay);
        }
        g_cleanup_wanted = true;
        break;
    case OBS_FRONTEND_EVENT_REPLAY_BUFFER_SAVED:
        on_main_replay_saved();
        break;
    case OBS_FRONTEND_EVENT_RECORDING_STARTING:
        prepare_synced_start(false);
        break;
    case OBS_FRONTEND_EVENT_RECORDING_STARTED:
        on_main_record_started();
        break;
    case OBS_FRONTEND_EVENT_RECORDING_PAUSED:
        pause_records(true);
        break;
    case OBS_FRONTEND_EVENT_RECORDING_UNPAUSED:
        pause_records(false);
        break;
    case OBS_FRONTEND_EVENT_RECORDING_STOPPED:
        on_main_record_stopped();
        break;
    case OBS_FRONTEND_EVENT_EXIT:
        teardown_all();
        break;
    default:
        break;
    }
}

void on_save_hotkey(void*, obs_hotkey_id, obs_hotkey_t*, bool pressed) {
    if (!pressed) return;
    if (!obs_frontend_replay_buffer_active()) return;
    {
        std::lock_guard lock(g_save_mutex);
        g_combined_save = true;
        g_combined_save_time = std::chrono::steady_clock::now();
        g_main_replay_path.clear();
        for (Track& t : g_tracks) t.replay_path.clear();
    }
    // All buffers cut at the same instant, so the clips end on the same frame
    save_replays();
    obs_frontend_replay_buffer_save();
}

void on_save_load(obs_data_t* save_data, bool saving, void*) {
    if (g_save_hotkey == OBS_INVALID_HOTKEY_ID) return;
    if (saving) {
        obs_data_array_t* arr = obs_hotkey_save(g_save_hotkey);
        obs_data_set_array(save_data, "depth_capture_save_replay_hotkey", arr);
        obs_data_array_release(arr);
    } else {
        obs_data_array_t* arr = obs_data_get_array(save_data, "depth_capture_save_replay_hotkey");
        if (arr) {
            obs_hotkey_load(g_save_hotkey, arr);
            obs_data_array_release(arr);
        }
    }
}

} // namespace

bool capture_output_active(Channel channel) {
    return g_tracks[static_cast<int>(channel)].in_use;
}

void capture_outputs_init() {
    for (const Channel channel : kAllChannels) g_tracks[static_cast<int>(channel)].channel = channel;
    obs_frontend_add_event_callback(on_frontend_event, nullptr);
    obs_add_tick_callback(sync_tick, nullptr);
    obs_frontend_add_save_callback(on_save_load, nullptr);
    g_save_hotkey = obs_hotkey_register_frontend("DepthCapture.SaveReplay",
                                                 "Save Replay (with depth, normals and wireframe, in sync)",
                                                 on_save_hotkey, nullptr);
}

void capture_outputs_shutdown() {
    obs_frontend_remove_event_callback(on_frontend_event, nullptr);
    obs_remove_tick_callback(sync_tick, nullptr);
    obs_frontend_remove_save_callback(on_save_load, nullptr);
    if (g_save_hotkey != OBS_INVALID_HOTKEY_ID) {
        obs_hotkey_unregister(g_save_hotkey);
        g_save_hotkey = OBS_INVALID_HOTKEY_ID;
    }
    teardown_all();
}
