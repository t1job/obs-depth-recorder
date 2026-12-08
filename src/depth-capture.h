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

#define DC_LOG(level, fmt, ...) blog(level, "[depth-capture] " fmt, ##__VA_ARGS__)

// Registered in depth-source.cpp
extern struct obs_source_info depth_source_info;

// Returns a new reference to the active Depth Capture source (or nullptr).
// Caller must obs_source_release() it.
obs_source_t* depth_source_get_active();

// Output side (depth-output.cpp)
void depth_outputs_init();
void depth_outputs_shutdown();
