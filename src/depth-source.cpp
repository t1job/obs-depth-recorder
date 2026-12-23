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

// "Depth Capture" source: hooks a game (DX11) with depth_hook.dll and shows its
// depth buffer, read straight from the GPU through a shared texture.

#include "depth-capture.h"
#include "common/config.h"
#include "injector.h"

#include <graphics/graphics.h>
#include <util/platform.h>

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <string>

namespace {

std::mutex g_active_mutex;
obs_source_t* g_active_source = nullptr;  // weak; set while a Depth Capture source exists

std::wstring utf8_to_wide(const char* s) {
    if (!s || !*s) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n - 1 : 0), L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
    return w;
}

std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n - 1 : 0), '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    return s;
}

bool iequals(const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

std::wstring exe_name_of_pid(DWORD pid) {
    std::wstring out;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return out;
    wchar_t buf[MAX_PATH]{};
    DWORD len = MAX_PATH;
    if (QueryFullProcessImageNameW(p, 0, buf, &len)) {
        out = buf;
        const size_t slash = out.find_last_of(L"\\/");
        if (slash != std::wstring::npos) out = out.substr(slash + 1);
    }
    CloseHandle(p);
    return out;
}

struct FindPidCtx {
    std::wstring exe;
    DWORD best = 0;
    int best_area = -1;  // prefer the window with the largest visible area
};

// Games like Roblox Studio run several processes of the same name; only one
// owns the rendering window. Pick the PID whose visible top-level window is
// biggest, so we hook the one that actually draws.
DWORD find_pid_by_exe(const std::wstring& exe) {
    if (exe.empty()) return 0;
    FindPidCtx ctx{exe};
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<FindPidCtx*>(lp);
            if (!IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER)) return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (!pid || pid == GetCurrentProcessId()) return TRUE;
            if (!iequals(exe_name_of_pid(pid), c->exe)) return TRUE;
            RECT r{};
            if (!GetClientRect(hwnd, &r)) return TRUE;
            const int area = static_cast<int>(r.right - r.left) * static_cast<int>(r.bottom - r.top);
            if (area > c->best_area) {
                c->best_area = area;
                c->best = pid;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    if (ctx.best) return ctx.best;

    // Fallback: first process with this name (windowless, but better than nothing)
    DWORD found = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (iequals(pe.szExeFile, exe)) {
                found = pe.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

bool pid_alive(DWORD pid) {
    if (!pid) return false;
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!p) return false;
    const bool alive = WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
    CloseHandle(p);
    return alive;
}

// exe name -> window title, for every visible top-level window
std::map<std::wstring, std::wstring> list_windowed_processes() {
    std::map<std::wstring, std::wstring> out;
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* m = reinterpret_cast<std::map<std::wstring, std::wstring>*>(lp);
            if (!IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER)) return TRUE;
            wchar_t title[256]{};
            if (GetWindowTextW(hwnd, title, 256) <= 0) return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (!pid || pid == GetCurrentProcessId()) return TRUE;
            const std::wstring exe = exe_name_of_pid(pid);
            if (!exe.empty() && !m->count(exe)) (*m)[exe] = title;
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&out));
    return out;
}

struct DepthSource {
    obs_source_t* source = nullptr;
    dr::SharedConfigView cfg;

    std::wstring target_exe;
    DWORD injected_pid = 0;
    DWORD failed_pid = 0;
    std::set<DWORD> loaded_pids;  // processes that already have the hook DLL
    std::string inject_error;
    bool force_inject = false;

    gs_texture_t* tex = nullptr;
    LONG tex_seq = -1;
    uint32_t width = 0;
    uint32_t height = 0;

    float poll_timer = 0.0f;
    int no_depth_polls = 0;
    LONG last_frame = 0;
    obs_hotkey_id cycle_hotkey = OBS_INVALID_HOTKEY_ID;
};

void destroy_texture(DepthSource* ds) {
    if (!ds->tex) return;
    obs_enter_graphics();
    gs_texture_destroy(ds->tex);
    obs_leave_graphics();
    ds->tex = nullptr;
}

void push_settings(DepthSource* ds, obs_data_t* settings) {
    dr::SharedConfig* c = ds->cfg.get();
    if (!c) return;
    InterlockedExchange(&c->obs_mode, 1);
    InterlockedExchange(&c->recording, 0);
    InterlockedExchange(&c->preview_enabled, 0);
    InterlockedExchange(&c->depth_enabled, 1);
    InterlockedExchange(&c->depth_mode, static_cast<LONG>(dr::DepthMode::Gray8));
    InterlockedExchange(&c->linearize, obs_data_get_bool(settings, "linearize") ? 1 : 0);
    InterlockedExchange(&c->reversed_z, obs_data_get_bool(settings, "reversed_z") ? 1 : 0);
    InterlockedExchange(&c->overlay_enabled, obs_data_get_bool(settings, "overlay") ? 1 : 0);
    c->z_near = static_cast<float>(obs_data_get_double(settings, "z_near"));
    c->z_far = static_cast<float>(obs_data_get_double(settings, "z_far"));
}

// Games such as Roblox Studio run several processes with the same name, and the
// biggest window changes as they are opened, resized and minimized. Stay with
// the one we have for as long as it is delivering depth.
bool current_hook_working(DepthSource* ds) {
    const dr::SharedConfig* c = ds->cfg.get();
    return c && ds->injected_pid && c->hooked_pid == static_cast<LONG>(ds->injected_pid) &&
           c->candidate_depth_count > 0 && pid_alive(ds->injected_pid) &&
           iequals(exe_name_of_pid(ds->injected_pid), ds->target_exe);
}

void set_injected_pid(DepthSource* ds, DWORD pid) {
    ds->injected_pid = pid;
    if (dr::SharedConfig* c = ds->cfg.get()) {
        InterlockedExchange(&c->candidate_depth_count, 0);
        InterlockedExchange(&c->target_pid, static_cast<LONG>(pid));
    }
}

void try_inject(DepthSource* ds) {
    if (!ds->force_inject && current_hook_working(ds)) return;
    std::erase_if(ds->loaded_pids, [](DWORD p) { return !pid_alive(p); });

    const DWORD pid = find_pid_by_exe(ds->target_exe);
    if (!pid) {
        if (ds->injected_pid && !pid_alive(ds->injected_pid)) {
            set_injected_pid(ds, 0);
            destroy_texture(ds);
            ds->tex_seq = -1;
        }
        return;
    }
    if (!ds->force_inject && (pid == ds->injected_pid || pid == ds->failed_pid)) return;
    if (!ds->force_inject && ds->loaded_pids.count(pid)) {
        set_injected_pid(ds, pid);
        ds->failed_pid = 0;
        ds->inject_error.clear();
        DC_LOG(LOG_INFO, "switched to pid %lu", pid);
        return;
    }
    ds->force_inject = false;

    char* dll_utf8 = obs_module_file("depth_hook.dll");
    if (!dll_utf8) {
        ds->inject_error = "depth_hook.dll is missing from the plugin's data folder.";
        ds->failed_pid = pid;
        DC_LOG(LOG_WARNING, "%s", ds->inject_error.c_str());
        return;
    }
    const std::wstring dll = utf8_to_wide(dll_utf8);
    bfree(dll_utf8);

    std::wstring err;
    if (dr::inject_dll(pid, dll, &err)) {
        ds->loaded_pids.insert(pid);
        set_injected_pid(ds, pid);
        ds->failed_pid = 0;
        ds->inject_error.clear();
        DC_LOG(LOG_INFO, "hooked %s (pid %lu)", wide_to_utf8(ds->target_exe).c_str(), pid);
    } else {
        ds->failed_pid = pid;
        ds->inject_error = wide_to_utf8(err);
        DC_LOG(LOG_WARNING, "hook failed for pid %lu: %s", pid, ds->inject_error.c_str());
    }
}

// The last image stays up when there is no depth, so note it in the log
void log_if_stuck(DepthSource* ds) {
    const dr::SharedConfig* c = ds->cfg.get();
    if (!c || !ds->injected_pid || c->hooked_pid != static_cast<LONG>(ds->injected_pid)) return;
    const bool stuck = c->shared_frame == ds->last_frame || !c->shared_has_depth;
    ds->last_frame = c->shared_frame;
    if (!stuck) {
        if (ds->no_depth_polls >= 3) DC_LOG(LOG_INFO, "depth is back");
        ds->no_depth_polls = 0;
    } else if (++ds->no_depth_polls == 3) {
        DC_LOG(LOG_WARNING, "no new depth for 3 seconds (%ldx%ld, %ld buffers found)", c->shared_width,
               c->shared_height, c->candidate_depth_count);
    }
}

void cycle_buffer(DepthSource* ds) {
    if (dr::SharedConfig* c = ds->cfg.get()) InterlockedIncrement(&c->cycle_depth_seq);
}

// ---------------- obs_source_info callbacks ----------------

const char* ds_get_name(void*) {
    return "Depth Capture";
}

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

void ds_update(void* data, obs_data_t* settings) {
    auto* ds = static_cast<DepthSource*>(data);
    const std::string exe8 = clean_exe_setting(obs_data_get_string(settings, "target_exe"));
    if (exe8 != obs_data_get_string(settings, "target_exe")) {
        obs_data_set_string(settings, "target_exe", exe8.c_str());
    }
    const std::wstring exe = utf8_to_wide(exe8.c_str());
    if (!iequals(exe, ds->target_exe)) {
        ds->target_exe = exe;
        ds->failed_pid = 0;
        ds->inject_error.clear();
    }
    push_settings(ds, settings);
}

void* ds_create(obs_data_t* settings, obs_source_t* source) {
    auto* ds = new DepthSource();
    ds->source = source;
    ds->cfg.open_or_create(true);

    {
        std::lock_guard lock(g_active_mutex);
        if (g_active_source) {
            DC_LOG(LOG_WARNING, "more than one Depth Capture source; only one game can be hooked at a time");
        }
        g_active_source = source;
    }

    ds->cycle_hotkey = obs_hotkey_register_source(
        source, "DepthCapture.NextBuffer", "Depth Capture: next depth buffer",
        [](void* d, obs_hotkey_id, obs_hotkey_t*, bool pressed) {
            if (pressed) cycle_buffer(static_cast<DepthSource*>(d));
        },
        ds);

    ds_update(ds, settings);
    return ds;
}

void ds_destroy(void* data) {
    auto* ds = static_cast<DepthSource*>(data);
    {
        std::lock_guard lock(g_active_mutex);
        if (g_active_source == ds->source) g_active_source = nullptr;
    }
    if (ds->cycle_hotkey != OBS_INVALID_HOTKEY_ID) obs_hotkey_unregister(ds->cycle_hotkey);
    destroy_texture(ds);
    if (dr::SharedConfig* c = ds->cfg.get()) {
        // Tell the hook to unload itself from the game
        InterlockedExchange(&c->obs_mode, 0);
        InterlockedExchange(&c->target_pid, 0);
        InterlockedIncrement(&c->unload_seq);
    }
    delete ds;
}

void ds_defaults(obs_data_t* settings) {
    obs_data_set_default_string(settings, "target_exe", "");
    obs_data_set_default_double(settings, "z_near", 0.1);
    obs_data_set_default_double(settings, "z_far", 2000.0);
    obs_data_set_default_bool(settings, "reversed_z", true);
    obs_data_set_default_bool(settings, "linearize", true);
    obs_data_set_default_bool(settings, "overlay", false);
    obs_data_set_default_bool(settings, "outputs_enabled", true);
    obs_data_set_default_int(settings, "scale_mode", 1);
    obs_data_set_default_int(settings, "cqp", 16);
}

void fill_process_list(obs_property_t* list, const char* current) {
    obs_property_list_clear(list);
    bool have_current = false;
    for (const auto& [exe, title] : list_windowed_processes()) {
        const std::string exe8 = wide_to_utf8(exe);
        std::string label = "[" + exe8 + "] " + wide_to_utf8(title);
        if (label.size() > 90) label = label.substr(0, 87) + "...";
        obs_property_list_add_string(list, label.c_str(), exe8.c_str());
        if (current && _stricmp(current, exe8.c_str()) == 0) have_current = true;
    }
    if (current && *current && !have_current) {
        obs_property_list_insert_string(list, 0, (std::string("[") + current + "] (not running)").c_str(), current);
    }
}

std::string build_status(DepthSource* ds) {
    dr::SharedConfig* c = ds->cfg.get();
    if (ds->target_exe.empty()) return "Pick the game's window above.";
    if (!ds->inject_error.empty()) return "Could not hook: " + ds->inject_error;
    if (!ds->injected_pid) return "Waiting for " + wide_to_utf8(ds->target_exe) + " to start...";
    if (!c || c->hooked_pid != static_cast<LONG>(ds->injected_pid)) {
        return "Hooked, waiting for the game to draw a frame. (DX11 games only for now.)";
    }
    if (c->active_backend != 1) return "This game isn't using DirectX 11, which OBS mode needs for now.";
    std::string s = "Hooked. Depth buffers found: " + std::to_string(c->candidate_depth_count);
    if (c->candidate_depth_count > 0) {
        s += " (using #" + std::to_string(c->selected_depth_index + 1) + ")";
    }
    s += ". " + std::to_string(c->shared_width) + "x" + std::to_string(c->shared_height);
    if (!c->shared_has_depth) s += ". No depth this frame: try 'Next depth buffer'.";
    return s;
}

obs_properties_t* ds_properties(void* data) {
    auto* ds = static_cast<DepthSource*>(data);
    obs_properties_t* props = obs_properties_create();

    obs_data_t* settings = obs_source_get_settings(ds->source);
    const char* current = obs_data_get_string(settings, "target_exe");

    obs_property_t* list = obs_properties_add_list(props, "target_exe", "Game", OBS_COMBO_TYPE_LIST,
                                                   OBS_COMBO_FORMAT_STRING);
    fill_process_list(list, current);
    obs_data_release(settings);

    obs_properties_add_button(props, "refresh", "Refresh window list",
                              [](obs_properties_t* p, obs_property_t*, void* d) -> bool {
                                  auto* s = static_cast<DepthSource*>(d);
                                  obs_data_t* st = obs_source_get_settings(s->source);
                                  fill_process_list(obs_properties_get(p, "target_exe"),
                                                    obs_data_get_string(st, "target_exe"));
                                  obs_data_release(st);
                                  return true;
                              });
    obs_properties_add_button(props, "reattach", "Hook again",
                              [](obs_properties_t*, obs_property_t*, void* d) -> bool {
                                  auto* s = static_cast<DepthSource*>(d);
                                  s->force_inject = true;
                                  s->failed_pid = 0;
                                  s->inject_error.clear();
                                  return false;
                              });
    obs_properties_add_button(props, "next_buffer", "Next depth buffer (wrong image? press this)",
                              [](obs_properties_t*, obs_property_t*, void* d) -> bool {
                                  cycle_buffer(static_cast<DepthSource*>(d));
                                  return false;
                              });

    obs_properties_add_float_slider(props, "z_near", "Z-Near", 0.01, 10.0, 0.01);
    obs_properties_add_float(props, "z_far", "Z-Far (raise if everything looks white)", 1.0, 100000.0, 50.0);
    obs_properties_add_bool(props, "reversed_z", "Reversed-Z (toggle if near/far look flipped)");
    obs_properties_add_bool(props, "linearize", "Linearize depth");
    obs_properties_add_bool(props, "overlay",
                            "Show FPS marker in game (to see which view is hooked; turn OFF before recording)");

    obs_properties_add_bool(props, "outputs_enabled", "Save depth video with Replay Buffer and Recording");
    obs_property_t* sm = obs_properties_add_list(props, "scale_mode", "Fit depth to output", OBS_COMBO_TYPE_LIST,
                                                 OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(sm, "Stretch", 0);
    obs_property_list_add_int(sm, "Fit (keep aspect, bars)", 1);
    obs_property_list_add_int(sm, "Fill (keep aspect, crop)", 2);
    obs_properties_add_int_slider(props, "cqp", "Depth video quality (lower = better, bigger)", 1, 30, 1);

    obs_properties_add_text(props, "status", build_status(ds).c_str(), OBS_TEXT_INFO);
    return props;
}

void ds_tick(void* data, float seconds) {
    auto* ds = static_cast<DepthSource*>(data);

    ds->poll_timer += seconds;
    if (ds->poll_timer >= 1.0f || ds->force_inject) {
        ds->poll_timer = 0.0f;
        if (!ds->cfg.get()) ds->cfg.open_or_create(true);
        try_inject(ds);
        log_if_stuck(ds);
    }

    dr::SharedConfig* c = ds->cfg.get();
    if (!c) return;
    const LONG seq = c->shared_seq;
    if (seq != ds->tex_seq) {
        ds->tex_seq = seq;
        const uint32_t handle = static_cast<uint32_t>(c->shared_handle);
        obs_enter_graphics();
        if (ds->tex) gs_texture_destroy(ds->tex);
        ds->tex = handle ? gs_texture_open_shared(handle) : nullptr;
        obs_leave_graphics();
        ds->width = ds->tex ? static_cast<uint32_t>(c->shared_width) : 0;
        ds->height = ds->tex ? static_cast<uint32_t>(c->shared_height) : 0;
        if (handle && !ds->tex) DC_LOG(LOG_WARNING, "could not open shared depth texture");
    }
}

void ds_render(void* data, gs_effect_t*) {
    auto* ds = static_cast<DepthSource*>(data);
    if (!ds->tex) return;
    obs_source_draw(ds->tex, 0, 0, 0, 0, false);
}

uint32_t ds_width(void* data) {
    return static_cast<DepthSource*>(data)->width;
}

uint32_t ds_height(void* data) {
    return static_cast<DepthSource*>(data)->height;
}

obs_source_info make_info() {
    obs_source_info info{};
    info.id = "depth_capture_source";
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_DO_NOT_DUPLICATE;
    info.get_name = ds_get_name;
    info.create = ds_create;
    info.destroy = ds_destroy;
    info.update = ds_update;
    info.get_defaults = ds_defaults;
    info.get_properties = ds_properties;
    info.video_tick = ds_tick;
    info.video_render = ds_render;
    info.get_width = ds_width;
    info.get_height = ds_height;
    info.icon_type = OBS_ICON_TYPE_GAME_CAPTURE;
    return info;
}

} // namespace

obs_source_info depth_source_info = make_info();

obs_source_t* depth_source_get_active() {
    std::lock_guard lock(g_active_mutex);
    return g_active_source ? obs_source_get_ref(g_active_source) : nullptr;
}
