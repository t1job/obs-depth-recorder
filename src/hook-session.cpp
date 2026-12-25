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

#include "hook-session.h"
#include "injector.h"

#include <filesystem>
#include <util/platform.h>

#include <windows.h>
#include <tlhelp32.h>

#include <atomic>
#include <map>
#include <mutex>
#include <set>

namespace {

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

// Guards everything below. Sources call in from the UI and the graphics thread.
std::recursive_mutex g_mutex;
dr::SharedConfigView g_view;
int g_users[kChannelCount]{};

std::wstring g_target;
DWORD g_pid = 0;  // the process we capture
DWORD g_failed_pid = 0;
std::set<DWORD> g_loaded_pids;  // processes that already have the hook DLL
std::string g_error;
bool g_hook_again = false;

uint64_t g_next_check = 0;
LONG g_last_frame = 0;
int g_checks_without_picture = 0;

volatile LONG& enabled_flag(dr::SharedConfig* c, Channel channel) {
    switch (channel) {
    case Channel::Normal: return c->normal_enabled;
    case Channel::Wire: return c->wire_enabled;
    default: return c->depth_enabled;
    }
}

void start_session(dr::SharedConfig* c) {
    InterlockedExchange(&c->recording, 0);
    InterlockedExchange(&c->preview_enabled, 0);
    InterlockedExchange(&c->obs_mode, 1);
}

// Games such as Roblox Studio run several processes with the same name, and the
// biggest window changes as they are opened, resized and minimized. Stay with
// the one we have for as long as it is delivering depth.
bool current_hook_working() {
    const dr::SharedConfig* c = g_view.get();
    return c && g_pid && c->hooked_pid == static_cast<LONG>(g_pid) && c->candidate_depth_count > 0 && pid_alive(g_pid) &&
           iequals(exe_name_of_pid(g_pid), g_target);
}

void set_pid(DWORD pid) {
    g_pid = pid;
    if (dr::SharedConfig* c = g_view.get()) {
        InterlockedExchange(&c->hook_version, 0);
        InterlockedExchange(&c->candidate_depth_count, 0);
        InterlockedExchange(&c->target_pid, static_cast<LONG>(pid));
    }
}

void forget_textures() {
    dr::SharedConfig* c = g_view.get();
    if (!c) return;
    InterlockedExchange(&c->shared_handle, 0);
    InterlockedExchange(&c->shared_normal_handle, 0);
    InterlockedExchange(&c->shared_wire_handle, 0);
    InterlockedIncrement(&c->shared_seq);
}

void try_inject() {
    if (!g_hook_again && current_hook_working()) return;
    std::erase_if(g_loaded_pids, [](DWORD p) { return !pid_alive(p); });

    const DWORD pid = find_pid_by_exe(g_target);
    if (!pid) {
        if (g_pid && !pid_alive(g_pid)) {
            set_pid(0);
            forget_textures();
        }
        return;
    }
    if (!g_hook_again && (pid == g_pid || pid == g_failed_pid)) return;
    if (!g_hook_again && g_loaded_pids.count(pid)) {
        set_pid(pid);
        g_failed_pid = 0;
        g_error.clear();
        DC_LOG(LOG_INFO, "switched to pid %lu", pid);
        return;
    }
    g_hook_again = false;

    char* dll_utf8 = obs_module_file("depth_hook.dll");
    if (!dll_utf8) {
        g_error = "depth_hook.dll is missing from the plugin's data folder.";
        g_failed_pid = pid;
        DC_LOG(LOG_WARNING, "%s", g_error.c_str());
        return;
    }
    // Relative to OBS when the plugin is in its folder, which means nothing to the game
    std::error_code ec;
    const std::wstring dll = std::filesystem::absolute(utf8_to_wide(dll_utf8), ec).wstring();
    bfree(dll_utf8);

    std::wstring err;
    if (dr::inject_dll(pid, dll, &err)) {
        g_loaded_pids.insert(pid);
        set_pid(pid);
        g_failed_pid = 0;
        g_error.clear();
        DC_LOG(LOG_INFO, "hooked %s (pid %lu)", wide_to_utf8(g_target).c_str(), pid);
    } else {
        g_failed_pid = pid;
        g_error = wide_to_utf8(err);
        DC_LOG(LOG_WARNING, "hook failed for pid %lu: %s", pid, g_error.c_str());
    }
}

// The last image stays up when there is no new one, so note it in the log
void log_if_stuck() {
    const dr::SharedConfig* c = g_view.get();
    if (!c || !g_pid || c->hooked_pid != static_cast<LONG>(g_pid)) return;
    bool any = false;
    for (const Channel ch : kAllChannels) any |= g_users[static_cast<int>(ch)] > 0 && hook::has_picture(ch);
    const bool stuck = c->shared_frame == g_last_frame || !any;
    g_last_frame = c->shared_frame;
    if (!stuck) {
        if (g_checks_without_picture >= 3) DC_LOG(LOG_INFO, "depth is back");
        g_checks_without_picture = 0;
    } else if (++g_checks_without_picture == 3) {
        DC_LOG(LOG_WARNING, "no new depth for 3 seconds (%ldx%ld, %ld buffers found)", c->shared_width,
               c->shared_height, c->candidate_depth_count);
    }
}

} // namespace

namespace hook {

dr::SharedConfig* config() {
    std::lock_guard lock(g_mutex);
    return g_view.get();
}

void add_user(Channel channel) {
    std::lock_guard lock(g_mutex);
    if (!g_view.get()) g_view.open_or_create(true);
    dr::SharedConfig* c = g_view.get();
    int total = 0;
    for (const int n : g_users) total += n;
    ++g_users[static_cast<int>(channel)];
    if (!c) return;
    if (total == 0) {
        for (const Channel ch : kAllChannels) InterlockedExchange(&enabled_flag(c, ch), 0);
        start_session(c);
    }
    InterlockedExchange(&enabled_flag(c, channel), 1);
}

void remove_user(Channel channel) {
    std::lock_guard lock(g_mutex);
    dr::SharedConfig* c = g_view.get();
    if (--g_users[static_cast<int>(channel)] == 0 && c) InterlockedExchange(&enabled_flag(c, channel), 0);
    for (const int n : g_users) {
        if (n > 0) return;
    }
    if (c) {
        // Tell the hook that nobody is watching anymore
        InterlockedExchange(&c->obs_mode, 0);
        InterlockedExchange(&c->target_pid, 0);
        InterlockedIncrement(&c->unload_seq);
    }
    g_view.close();
    g_target.clear();
    g_pid = g_failed_pid = 0;
    g_loaded_pids.clear();
    g_error.clear();
    g_hook_again = false;
    g_checks_without_picture = 0;
}

std::string target() {
    std::lock_guard lock(g_mutex);
    return wide_to_utf8(g_target);
}

void set_target(const std::string& exe) {
    std::lock_guard lock(g_mutex);
    const std::wstring wide = utf8_to_wide(exe.c_str());
    if (iequals(wide, g_target)) return;
    g_target = wide;
    g_failed_pid = 0;
    g_error.clear();
}

void tick() {
    std::lock_guard lock(g_mutex);
    const uint64_t now = os_gettime_ns();
    if (now < g_next_check && !g_hook_again) return;
    g_next_check = now + 1000000000ULL;
    if (!g_view.get()) return;
    try_inject();
    log_if_stuck();
}

void hook_again() {
    std::lock_guard lock(g_mutex);
    g_hook_again = true;
    g_failed_pid = 0;
    g_error.clear();
}

void next_buffer() {
    std::lock_guard lock(g_mutex);
    if (dr::SharedConfig* c = g_view.get()) InterlockedIncrement(&c->cycle_depth_seq);
}

std::string status() {
    std::lock_guard lock(g_mutex);
    const dr::SharedConfig* c = g_view.get();
    if (g_target.empty()) return "Pick the game's window above.";
    if (!g_error.empty()) return "Could not hook: " + g_error;
    if (!g_pid) return "Waiting for " + wide_to_utf8(g_target) + " to start...";
    if (!c || c->hooked_pid != static_cast<LONG>(g_pid)) {
        return "Hooked, waiting for the game to draw a frame. (DX11 games only for now.)";
    }
    if (c->active_backend != 1) return "This game isn't using DirectX 11, which OBS mode needs for now.";
    if (c->hook_version < dr::kHookVersion) {
        return "The game still uses an older version of this plugin. Restart the game to finish updating.";
    }
    std::string s = "Hooked. Depth buffers found: " + std::to_string(c->candidate_depth_count);
    if (c->candidate_depth_count > 0) s += " (using #" + std::to_string(c->selected_depth_index + 1) + ")";
    return s + ". " + std::to_string(c->shared_width) + "x" + std::to_string(c->shared_height);
}

uint32_t texture_handle(Channel channel) {
    std::lock_guard lock(g_mutex);
    const dr::SharedConfig* c = g_view.get();
    if (!c) return 0;
    switch (channel) {
    case Channel::Normal: return static_cast<uint32_t>(c->shared_normal_handle);
    case Channel::Wire: return static_cast<uint32_t>(c->shared_wire_handle);
    default: return static_cast<uint32_t>(c->shared_handle);
    }
}

bool has_picture(Channel channel) {
    std::lock_guard lock(g_mutex);
    const dr::SharedConfig* c = g_view.get();
    if (!c) return false;
    switch (channel) {
    case Channel::Normal: return c->shared_normal_ok != 0;
    case Channel::Wire: return c->shared_wire_ok != 0;
    default: return c->shared_has_depth != 0;
    }
}

std::vector<std::pair<std::string, std::string>> list_games() {
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& [exe, title] : list_windowed_processes()) {
        const std::string exe8 = wide_to_utf8(exe);
        std::string label = "[" + exe8 + "] " + wide_to_utf8(title);
        if (label.size() > 90) {
            size_t end = 87;
            while (end > 0 && (label[end] & 0xC0) == 0x80) --end;  // not in the middle of a character
            label = label.substr(0, end) + "...";
        }
        out.emplace_back(exe8, label);
    }
    return out;
}

} // namespace hook
