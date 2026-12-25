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

#include "depth-capture.h"

OBS_DECLARE_MODULE()

const char* obs_module_name(void) {
    return "Depth Capture";
}

const char* obs_module_description(void) {
    return "Records a game's depth buffer, normals and wireframe as separate videos next to OBS recordings and "
           "replay buffer saves.";
}

bool obs_module_load(void) {
    capture_sources_register();
    lossless_encoder_register();
    depth_trigger_register();
    capture_outputs_init();
    DC_LOG(LOG_INFO, "loaded");
    return true;
}

void obs_module_unload(void) {
    capture_outputs_shutdown();
    DC_LOG(LOG_INFO, "unloaded");
}
