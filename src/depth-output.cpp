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

// Depth outputs: a second Replay Buffer and Recording that run alongside OBS's
// own, render only the Depth Capture source, and save "<same name>_depth.<ext>".

#include "depth-capture.h"

#include <obs-frontend-api.h>
#include <util/platform.h>

#include <windows.h>
#include <shlobj.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <graphics/vec2.h>
#include <filesystem>
#include <mutex>
#include <string>
#include <util/config-file.h>

namespace fs = std::filesystem;

namespace {

struct Pipeline {
    obs_scene_t* scene = nullptr;
    obs_view_t* view = nullptr;
    video_t* video = nullptr;
    obs_encoder_t* venc = nullptr;
    obs_encoder_t* aenc = nullptr;
    obs_output_t* replay = nullptr;
    obs_output_t* record = nullptr;

    // Frame-exact recording start
    obs_encoder_group_t* group = nullptr;
    obs_encoder_t* main_venc = nullptr;
    obs_encoder_t* trigger_enc = nullptr;
    obs_output_t* trigger = nullptr;
};

Pipeline g;
std::mutex g_save_mutex;
std::string g_main_replay_path;   // last file saved by OBS's own replay buffer
std::string g_depth_replay_path;  // last file saved by ours (before rename)
std::chrono::steady_clock::time_point g_last_combined_save{};
obs_hotkey_id g_save_hotkey = OBS_INVALID_HOTKEY_ID;

enum class Sync { Idle, WaitingForMain, Releasing, Released };
std::mutex g_sync_mutex;  // guards g_sync, g_sync_time and g.trigger
Sync g_sync = Sync::Idle;
float g_sync_time = 0.0f;
int g_sync_ticks = 0;

std::mutex g_record_path_mutex;
std::string g_record_temp_path;   // where the depth recording is being written
std::string g_record_final_path;  // what to call it once finished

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

// OBS hands frames to CPU encoders (x264) one frame later than to GPU ones, so
// depth has to use the same kind as the main recording to show the same moment.
const char* pick_video_encoder() {
    bool gpu = true;
    if (obs_encoder_t* main = find_main_encoder()) {
        gpu = (obs_get_encoder_caps(obs_encoder_get_id(main)) & OBS_ENCODER_CAP_PASS_TEXTURE) != 0;
        obs_encoder_release(main);
    }
    static const char* gpu_ids[] = {"obs_nvenc_h264_tex", "jim_nvenc", "ffmpeg_nvenc", "obs_x264"};
    static const char* cpu_ids[] = {"obs_nvenc_h264_soft", "ffmpeg_nvenc", "obs_x264", "obs_x264"};
    for (const char* id : gpu ? gpu_ids : cpu_ids) {
        if (obs_get_encoder_codec(id)) return id;
    }
    return "obs_x264";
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

void teardown_pipeline() {
    if (g.replay) {
        obs_output_stop(g.replay);
        obs_output_release(g.replay);
        g.replay = nullptr;
    }
    if (g.record) {
        obs_output_stop(g.record);
        obs_output_release(g.record);
        g.record = nullptr;
    }
    drop_sync_group();
    if (g.venc) {
        obs_encoder_release(g.venc);
        g.venc = nullptr;
    }
    if (g.aenc) {
        obs_encoder_release(g.aenc);
        g.aenc = nullptr;
    }
    if (g.view) {
        obs_view_remove(g.view);
        obs_view_set_source(g.view, 0, nullptr);
        obs_view_destroy(g.view);
        g.view = nullptr;
        g.video = nullptr;
    }
    if (g.scene) {
        obs_scene_release(g.scene);
        g.scene = nullptr;
    }
}

void maybe_teardown() {
    const bool replay_active = g.replay && obs_output_active(g.replay);
    const bool record_active = g.record && obs_output_active(g.record);
    if (!replay_active && !record_active) teardown_pipeline();
}

bool ensure_pipeline() {
    if (g.video) return true;

    obs_source_t* src = depth_source_get_active();
    if (!src) {
        DC_LOG(LOG_INFO, "no Depth Capture source in this scene collection; depth outputs not started");
        return false;
    }
    obs_data_t* ss = obs_source_get_settings(src);
    const bool enabled = obs_data_get_bool(ss, "outputs_enabled");
    const int scale_mode = static_cast<int>(obs_data_get_int(ss, "scale_mode"));
    const int cqp = static_cast<int>(obs_data_get_int(ss, "cqp"));
    obs_data_release(ss);
    if (!enabled) {
        obs_source_release(src);
        return false;
    }

    // Same size and frame rate as OBS's own output, so the two line up 1:1
    obs_video_info ovi{};
    if (!obs_get_video_info(&ovi)) {
        obs_source_release(src);
        return false;
    }
    const uint32_t w = ovi.output_width & ~1u;
    const uint32_t h = ovi.output_height & ~1u;
    ovi.base_width = w;
    ovi.base_height = h;
    ovi.output_width = w;
    ovi.output_height = h;

    g.scene = obs_scene_create_private("Depth Capture (internal)");
    obs_sceneitem_t* item = obs_scene_add(g.scene, src);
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
    }

    g.view = obs_view_create();
    obs_view_set_source(g.view, 0, obs_scene_get_source(g.scene));
    g.video = obs_view_add2(g.view, &ovi);
    if (!g.video) {
        DC_LOG(LOG_ERROR, "could not create depth video mix");
        teardown_pipeline();
        return false;
    }

    const char* enc_id = pick_video_encoder();
    obs_data_t* vs = obs_data_create();
    if (strcmp(enc_id, "obs_x264") == 0) {
        obs_data_set_string(vs, "rate_control", "CRF");
        obs_data_set_int(vs, "crf", cqp);
        obs_data_set_string(vs, "preset", "veryfast");
    } else {
        obs_data_set_string(vs, "rate_control", "CQP");
        obs_data_set_int(vs, "cqp", cqp);
        obs_data_set_string(vs, "preset2", "p4");
        obs_data_set_string(vs, "multipass", "disabled");
        obs_data_set_string(vs, "profile", "high");
    }
    obs_data_set_int(vs, "keyint_sec", 1);
    g.venc = obs_video_encoder_create(enc_id, "Depth Capture video", vs, nullptr);
    obs_data_release(vs);

    // Game audio goes in too: handy for lining the clips up in an editor
    obs_data_t* as = obs_data_create();
    obs_data_set_int(as, "bitrate", 160);
    g.aenc = obs_audio_encoder_create("ffmpeg_aac", "Depth Capture audio", as, 0, nullptr);
    obs_data_release(as);

    if (!g.venc || !g.aenc) {
        DC_LOG(LOG_ERROR, "could not create depth encoders");
        teardown_pipeline();
        return false;
    }
    obs_encoder_set_video(g.venc, g.video);
    obs_encoder_set_audio(g.aenc, obs_get_audio());
    DC_LOG(LOG_INFO, "depth pipeline %ux%u, encoder %s, quality %d", w, h, enc_id, cqp);
    return true;
}

// Rename our replay to "<main replay name>_depth.<ext>" once both files exist
void try_pair_rename() {
    if (g_main_replay_path.empty() || g_depth_replay_path.empty()) return;
    const fs::path main_p = u8path(g_main_replay_path);
    const fs::path ours = u8path(g_depth_replay_path);
    fs::path target = main_p.parent_path() / main_p.stem();
    target += "_depth";
    target += ours.extension();
    std::error_code ec;
    fs::rename(ours, target, ec);
    if (ec) {
        DC_LOG(LOG_WARNING, "could not rename depth replay: %s", ec.message().c_str());
    } else {
        DC_LOG(LOG_INFO, "saved depth replay: %s", path_u8(target).c_str());
    }
    g_main_replay_path.clear();
    g_depth_replay_path.clear();
}

void on_depth_replay_saved(void*, calldata_t*) {
    if (!g.replay) return;
    calldata_t cd{};
    proc_handler_call(obs_output_get_proc_handler(g.replay), "get_last_replay", &cd);
    const char* path = calldata_string(&cd, "path");
    std::lock_guard lock(g_save_mutex);
    g_depth_replay_path = path ? path : "";
    calldata_free(&cd);
    try_pair_rename();
}

void save_depth_replay() {
    if (!g.replay || !obs_output_active(g.replay)) return;
    calldata_t cd{};
    proc_handler_call(obs_output_get_proc_handler(g.replay), "save", &cd);
    calldata_free(&cd);
}

void start_depth_replay() {
    if (g.replay && obs_output_active(g.replay)) return;
    if (!ensure_pipeline()) return;

    obs_output_t* main = obs_frontend_get_replay_buffer_output();
    obs_data_t* ms = main ? obs_output_get_settings(main) : nullptr;

    obs_data_t* s = obs_data_create();
    std::string dir;
    if (ms) dir = obs_data_get_string(ms, "directory");
    if (dir.empty()) {
        PWSTR videos = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &videos)) && videos) {
            dir = path_u8(fs::path(videos));
        }
        CoTaskMemFree(videos);
    }
    const std::string ext = ms ? obs_data_get_string(ms, "extension") : "mkv";
    std::string fmt = ms ? obs_data_get_string(ms, "format") : "Replay %CCYY-%MM-%DD %hh-%mm-%ss";
    if (fmt.empty()) fmt = "Replay %CCYY-%MM-%DD %hh-%mm-%ss";
    fmt += "_depth";
    const int64_t max_time = ms ? obs_data_get_int(ms, "max_time_sec") : 30;
    const int64_t max_size = ms ? obs_data_get_int(ms, "max_size_mb") : 512;

    obs_data_set_string(s, "directory", dir.c_str());
    obs_data_set_string(s, "format", fmt.c_str());
    obs_data_set_string(s, "extension", ext.empty() ? "mkv" : ext.c_str());
    obs_data_set_bool(s, "allow_spaces", true);
    obs_data_set_int(s, "max_time_sec", max_time > 0 ? max_time : 30);
    obs_data_set_int(s, "max_size_mb", max_size > 0 ? max_size : 512);

    if (ms) obs_data_release(ms);
    if (main) obs_output_release(main);

    if (!g.replay) {
        g.replay = obs_output_create("replay_buffer", "Depth Capture replay", s, nullptr);
        if (g.replay) {
            signal_handler_connect(obs_output_get_signal_handler(g.replay), "saved", on_depth_replay_saved,
                                   nullptr);
        }
    } else {
        obs_output_update(g.replay, s);
    }
    obs_data_release(s);
    if (!g.replay) return;

    obs_output_set_video_encoder(g.replay, g.venc);
    obs_output_set_audio_encoder(g.replay, g.aenc, 0);
    if (!obs_output_start(g.replay)) {
        DC_LOG(LOG_ERROR, "depth replay buffer failed to start: %s", obs_output_get_last_error(g.replay));
    } else {
        DC_LOG(LOG_INFO, "depth replay buffer started (%lld s)", static_cast<long long>(max_time));
    }
}

void stop_depth_replay() {
    if (g.replay) obs_output_stop(g.replay);
}

// While OBS's encoder is still in our group it can't start again: it would wait
// for a release that has already happened. Free it as soon as it is idle, and
// always before OBS starts another output with it.
void release_idle_group(void* = nullptr) {
    {
        std::lock_guard lock(g_sync_mutex);
        if (g_sync == Sync::WaitingForMain) return;
    }
    if (g.group && !obs_encoder_active(g.main_venc)) teardown_pipeline();
}

// The depth recording has finished and its file is closed
void on_depth_record_stopped(void*, calldata_t*) {
    obs_queue_task(OBS_TASK_UI, release_idle_group, nullptr, false);
    std::lock_guard lock(g_record_path_mutex);
    if (g_record_temp_path.empty()) return;
    std::error_code ec;
    if (g_record_final_path.empty()) {
        fs::remove(u8path(g_record_temp_path), ec);  // the main recording never started
    } else {
        fs::rename(u8path(g_record_temp_path), u8path(g_record_final_path), ec);
        if (ec) {
            DC_LOG(LOG_WARNING, "could not rename %s: %s", g_record_temp_path.c_str(), ec.message().c_str());
        } else {
            DC_LOG(LOG_INFO, "saved depth recording: %s", g_record_final_path.c_str());
        }
    }
    g_record_temp_path.clear();
    g_record_final_path.clear();
}

bool start_record_output(const std::string& path) {
    obs_data_t* s = obs_data_create();
    obs_data_set_string(s, "path", path.c_str());
    if (!g.record) {
        g.record = obs_output_create("ffmpeg_muxer", "Depth Capture recording", s, nullptr);
        if (g.record) {
            signal_handler_connect(obs_output_get_signal_handler(g.record), "stop", on_depth_record_stopped, nullptr);
        }
    } else {
        obs_output_update(g.record, s);
    }
    obs_data_release(s);
    if (!g.record) return false;

    obs_output_set_video_encoder(g.record, g.venc);
    obs_output_set_audio_encoder(g.record, g.aenc, 0);
    if (!obs_output_start(g.record)) {
        DC_LOG(LOG_ERROR, "depth recording failed to start: %s", obs_output_get_last_error(g.record));
        return false;
    }
    return true;
}

// Temporary name: the real one isn't known until the main recording starts
std::string make_temp_record_path() {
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
    char* name = os_generate_formatted_filename(ext, true, "Depth recording in progress %CCYY-%MM-%DD %hh-%mm-%ss");
    const std::string path = std::string(dir) + "/" + name;
    bfree(name);
    bfree(dir);
    return path;
}

// Make the depth recording begin on the same frame as OBS's own.
//
// OBS starts all encoders of a group on one frame, once every one of them is
// running. Ours starts here, before the main recording, so if it can't start the
// main one is never made to wait. An encoder that joins while the group is being
// released can miss its first frame and then never start, so the group has a
// third member that does nothing (depth-trigger.cpp). It starts a few frames
// after the other two are up, and that is what releases them.
void prepare_synced_record() {
    release_idle_group();
    if (g.record && obs_output_active(g.record)) return;
    maybe_teardown();

    obs_encoder_t* main_enc = find_main_encoder();
    if (!main_enc) return;
    const bool busy = obs_encoder_active(main_enc) || (g.venc && obs_encoder_active(g.venc));
    if (busy) {
        DC_LOG(LOG_INFO, "encoder already in use (replay buffer or stream); depth recording may start a few frames off");
        obs_encoder_release(main_enc);
        return;
    }
    const std::string path = make_temp_record_path();
    if (path.empty() || !ensure_pipeline()) {
        obs_encoder_release(main_enc);
        return;
    }

    g.trigger = depth_trigger_create(g.video, &g.trigger_enc);
    g.group = g.trigger ? obs_encoder_group_create() : nullptr;
    bool ok = g.group && obs_encoder_set_group(g.trigger_enc, g.group) && obs_encoder_set_group(g.venc, g.group);
    if (ok) {
        {
            std::lock_guard lock(g_record_path_mutex);
            g_record_temp_path = path;
            g_record_final_path.clear();
        }
        // Members can't be added once one has started. If ours then fails to
        // start, none has, and tearing down frees the main encoder right away.
        ok = obs_encoder_set_group(main_enc, g.group) && start_record_output(path);
    }
    if (ok) {
        g.main_venc = obs_encoder_get_ref(main_enc);
        std::lock_guard lock(g_sync_mutex);
        g_sync = Sync::WaitingForMain;
        g_sync_time = 0.0f;
    } else {
        DC_LOG(LOG_WARNING, "could not set up a synced start; depth recording may start a few frames off");
        teardown_pipeline();
        std::lock_guard lock(g_record_path_mutex);
        g_record_temp_path.clear();
    }
    obs_encoder_release(main_enc);
}

void cancel_synced_record(void*) {
    {
        std::lock_guard lock(g_sync_mutex);
        if (g_sync != Sync::WaitingForMain) return;
    }
    if (obs_frontend_recording_active()) return;
    DC_LOG(LOG_INFO, "the main recording didn't start; depth recording cancelled");
    if (g.record) obs_output_force_stop(g.record);
    maybe_teardown();
}

// Runs on the graphics thread once per frame
void sync_tick(void*, float seconds) {
    std::lock_guard lock(g_sync_mutex);
    if (g_sync == Sync::WaitingForMain) {
        g_sync_time += seconds;
        if (g_sync_time > 5.0f) {
            g_sync_time = 0.0f;
            obs_queue_task(OBS_TASK_UI, cancel_synced_record, nullptr, false);
        }
    } else if (g_sync == Sync::Releasing && ++g_sync_ticks > 2) {
        g_sync = Sync::Released;
        g_sync_ticks = 0;
        if (!obs_output_start(g.trigger)) {
            DC_LOG(LOG_ERROR, "start trigger failed: %s", obs_output_get_last_error(g.trigger));
        }
    } else if (g_sync == Sync::Released && ++g_sync_ticks > 10) {
        g_sync = Sync::Idle;  // both are recording; the trigger has done its job
        obs_output_stop(g.trigger);
    }
}

// OBS sends this right before it takes the time that ends its recording. Ending
// ours at the same moment makes both files stop on the same frame.
void on_main_record_stopping(void*, calldata_t*) {
    if (g.record) obs_output_stop(g.record);
}

void start_depth_record() {
    obs_output_t* main = obs_frontend_get_recording_output();
    if (!main) return;
    obs_data_t* ms = obs_output_get_settings(main);
    std::string path = obs_data_get_string(ms, "path");
    if (path.empty()) path = obs_data_get_string(ms, "url");
    obs_data_release(ms);
    const obs_encoder_t* main_enc = obs_output_get_video_encoder(main);
    signal_handler_connect(obs_output_get_signal_handler(main), "stopping", on_main_record_stopping, nullptr);
    obs_output_release(main);
    if (path.empty()) {
        DC_LOG(LOG_WARNING, "could not read the recording path; depth recording skipped");
        return;
    }

    const fs::path mp = u8path(path);
    std::string ext = path_u8(mp.extension());
    if (ext != ".mkv" && ext != ".mp4" && ext != ".mov") ext = ".mkv";
    fs::path out = mp.parent_path() / mp.stem();
    out += "_depth";
    out += ext;

    if (g.record && obs_output_active(g.record)) {
        if (!g.group) return;
        if (main_enc == g.main_venc) {
            {
                std::lock_guard lock(g_record_path_mutex);
                g_record_final_path = path_u8(out);
            }
            std::lock_guard lock(g_sync_mutex);
            g_sync = Sync::Releasing;
            g_sync_ticks = 0;
            DC_LOG(LOG_INFO, "depth recording (synced start): %s", path_u8(out).c_str());
            return;
        }
        DC_LOG(LOG_WARNING, "OBS recorded with a different encoder than expected; restarting depth unsynced");
        obs_output_force_stop(g.record);
        teardown_pipeline();
    }

    if (!ensure_pipeline()) return;
    if (start_record_output(path_u8(out))) DC_LOG(LOG_INFO, "depth recording: %s", path_u8(out).c_str());
}

void stop_depth_record() {
    if (obs_output_t* main = obs_frontend_get_recording_output()) {
        signal_handler_disconnect(obs_output_get_signal_handler(main), "stopping", on_main_record_stopping, nullptr);
        obs_output_release(main);
    }
    // Normally it is ending already; this is for when OBS's stopped by itself
    if (g.record) obs_output_stop(g.record);
}

void on_frontend_event(enum obs_frontend_event event, void*) {
    switch (event) {
    case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STARTING:
    case OBS_FRONTEND_EVENT_STREAMING_STARTING:
        release_idle_group();
        break;
    case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STARTED:
        start_depth_replay();
        break;
    case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STOPPED:
        stop_depth_replay();
        maybe_teardown();
        break;
    case OBS_FRONTEND_EVENT_RECORDING_STARTING:
        prepare_synced_record();
        break;
    case OBS_FRONTEND_EVENT_RECORDING_STARTED:
        start_depth_record();
        break;
    case OBS_FRONTEND_EVENT_RECORDING_PAUSED:
        if (g.record) obs_output_pause(g.record, true);
        break;
    case OBS_FRONTEND_EVENT_RECORDING_UNPAUSED:
        if (g.record) obs_output_pause(g.record, false);
        break;
    case OBS_FRONTEND_EVENT_RECORDING_STOPPED:
        stop_depth_record();
        maybe_teardown();
        break;
    case OBS_FRONTEND_EVENT_REPLAY_BUFFER_SAVED: {
        // OBS's own Save Replay was used: save ours too (unless our combined
        // hotkey already did, at the exact same moment)
        const auto now = std::chrono::steady_clock::now();
        const bool combined = now - g_last_combined_save < std::chrono::seconds(5);
        if (!combined) save_depth_replay();
        char* last = obs_frontend_get_last_replay();
        {
            std::lock_guard lock(g_save_mutex);
            g_main_replay_path = last ? last : "";
            try_pair_rename();
        }
        bfree(last);
        break;
    }
    case OBS_FRONTEND_EVENT_EXIT:
        teardown_pipeline();
        break;
    default:
        break;
    }
}

void on_save_hotkey(void*, obs_hotkey_id, obs_hotkey_t*, bool pressed) {
    if (!pressed) return;
    if (!obs_frontend_replay_buffer_active()) return;
    // Both buffers cut at the same instant, so the clips end on the same frame
    g_last_combined_save = std::chrono::steady_clock::now();
    save_depth_replay();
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

void depth_outputs_init() {
    obs_frontend_add_event_callback(on_frontend_event, nullptr);
    obs_add_tick_callback(sync_tick, nullptr);
    obs_frontend_add_save_callback(on_save_load, nullptr);
    g_save_hotkey = obs_hotkey_register_frontend("DepthCapture.SaveReplay", "Save Replay (with depth, in sync)",
                                                 on_save_hotkey, nullptr);
}

void depth_outputs_shutdown() {
    obs_frontend_remove_event_callback(on_frontend_event, nullptr);
    obs_remove_tick_callback(sync_tick, nullptr);
    obs_frontend_remove_save_callback(on_save_load, nullptr);
    if (g_save_hotkey != OBS_INVALID_HOTKEY_ID) {
        obs_hotkey_unregister(g_save_hotkey);
        g_save_hotkey = OBS_INVALID_HOTKEY_ID;
    }
    teardown_pipeline();
}
