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

// A video encoder that never emits a packet, and an output to run it.
// It can't be an audio encoder: OBS 33 divides by the frame rate divisor of every
// encoder in a group, which is 0 for audio.
// See the comment on prepare_synced_start() in capture-output.cpp for why this exists.

#include "depth-capture.h"

namespace {

constexpr char kEncoderId[] = "depth_capture_trigger_encoder";
constexpr char kOutputId[] = "depth_capture_trigger_output";

obs_encoder_info make_encoder() {
    obs_encoder_info info{};
    info.id = kEncoderId;
    info.type = OBS_ENCODER_VIDEO;
    info.codec = "depth_capture_none";
    info.caps = OBS_ENCODER_CAP_INTERNAL;
    info.get_name = [](void*) { return "Depth Capture start trigger"; };
    info.create = [](obs_data_t*, obs_encoder_t* encoder) -> void* { return encoder; };
    info.destroy = [](void*) {};
    info.update = [](void*, obs_data_t*) { return true; };  // OBS calls it for every member of a group
    info.encode = [](void*, encoder_frame*, encoder_packet*, bool* received) {
        *received = false;
        return true;
    };
    return info;
}

obs_output_info make_output() {
    obs_output_info info{};
    info.id = kOutputId;
    info.flags = OBS_OUTPUT_VIDEO | OBS_OUTPUT_ENCODED;
    info.get_name = [](void*) { return "Depth Capture start trigger"; };
    info.create = [](obs_data_t*, obs_output_t* output) -> void* { return output; };
    info.destroy = [](void*) {};
    info.start = [](void* data) {
        auto* output = static_cast<obs_output_t*>(data);
        return obs_output_can_begin_data_capture(output, 0) && obs_output_initialize_encoders(output, 0) &&
               obs_output_begin_data_capture(output, 0);
    };
    info.stop = [](void* data, uint64_t) { obs_output_end_data_capture(static_cast<obs_output_t*>(data)); };
    info.encoded_packet = [](void*, encoder_packet*) {};
    return info;
}

obs_encoder_info g_encoder_info = make_encoder();
obs_output_info g_output_info = make_output();

} // namespace

void depth_trigger_register() {
    obs_register_encoder(&g_encoder_info);
    obs_register_output(&g_output_info);
}

obs_output_t* depth_trigger_create(video_t* video, obs_encoder_t** encoder) {
    *encoder = obs_video_encoder_create(kEncoderId, "Depth Capture trigger", nullptr, nullptr);
    obs_output_t* output = obs_output_create(kOutputId, "Depth Capture trigger", nullptr, nullptr);
    if (!*encoder || !output) {
        obs_encoder_release(*encoder);
        obs_output_release(output);
        *encoder = nullptr;
        return nullptr;
    }
    obs_encoder_set_video(*encoder, video);
    obs_output_set_video_encoder(output, *encoder);
    return output;
}
