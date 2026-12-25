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

#pragma once
#include <obs-module.h>

#include <string>

#define DC_LOG(level, fmt, ...) blog(level, "[depth-capture] " fmt, ##__VA_ARGS__)

// What can be captured. Each has its own source and its own video file.
enum class Channel { Depth, Normal, Wire };
constexpr int kChannelCount = 3;
constexpr Channel kAllChannels[kChannelCount] = {Channel::Depth, Channel::Normal, Channel::Wire};

struct ChannelInfo {
    const char* source_id;
    const char* name;
    const char* suffix;  // "<recording>_<suffix>.mkv"
};
const ChannelInfo& channel_info(Channel channel);

// How a video is saved; the "format" setting of every source. For depth it is
// also how the hook encodes it (dr::DepthMode).
enum class Format { H264 = 0, ColorPhase = 1, Lossless = 2 };

// Sources (capture-source.cpp)
void capture_sources_register();
// Returns a new reference to the newest source of this kind, or nullptr.
obs_source_t* capture_source_get_active(Channel channel);
// Applies settings that had to wait for a recording to end
void capture_sources_refresh();

// Lossless RGB video encoder (lossless-encoder.cpp)
extern const char* const kLosslessEncoderId;
void lossless_encoder_register();
struct LosslessOptions {
    // OBS shows CPU encoders the picture one frame later than GPU ones, so label
    // frames one earlier to line up with a GPU recording
    bool match_gpu = false;
    // Begin again with a keyframe when OBS updates its encoder
    bool restart_on_update = false;
    // Every frame stands on its own, but only one in this many is marked as a
    // keyframe, which is where OBS lets a file begin
    int keyframe_interval = 1;
};
obs_encoder_t* lossless_encoder_create(const char* name, const LosslessOptions& options);
// OBS's muxer marks every file with the color range of OBS's own video. Taking
// that literally would change our values, so remove it from finished files.
void lossless_remove_color_tags(const std::string& path);

// Start trigger (depth-trigger.cpp): an encoder/output pair that produces nothing
// and only exists to be the last member of an encoder group to start.
void depth_trigger_register();
obs_output_t* depth_trigger_create(video_t* video, obs_encoder_t** encoder);

// Output side (capture-output.cpp)
void capture_outputs_init();
void capture_outputs_shutdown();
bool capture_output_active(Channel channel);
