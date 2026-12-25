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

// The connection to the game: finds it, loads depth_hook.dll into it and shares
// settings with it. All sources use the same one, so they show the same moment.

#pragma once
#include "common/config.h"
#include "depth-capture.h"

#include <string>
#include <utility>
#include <vector>

namespace hook {

// Shared settings and results; nullptr if they could not be set up
dr::SharedConfig* config();

// The first source of a kind turns its capture on, the last one turns it off
void add_user(Channel channel);
void remove_user(Channel channel);

std::string target();  // exe name
void set_target(const std::string& exe);

void tick();       // call often; it does its work once a second
void hook_again();
void next_buffer();
std::string status();

// Handle of the picture's texture (0 if there is none), and whether the last frame had one
uint32_t texture_handle(Channel channel);
bool has_picture(Channel channel);

// (exe name, label) of everything with a window
std::vector<std::pair<std::string, std::string>> list_games();

} // namespace hook
