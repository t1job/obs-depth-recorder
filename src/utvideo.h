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

// A small Ut Video encoder (RGB24, FourCC ULRG): lossless, and fast enough to
// run while recording. OBS has no lossless RGB encoder of its own.

#pragma once
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

class UtVideoEncoder {
public:
    static constexpr uint32_t kFourCC = 0x47524C55;  // "ULRG" as it is stored in files

    UtVideoEncoder(uint32_t width, uint32_t height);
    ~UtVideoEncoder();
    UtVideoEncoder(const UtVideoEncoder&) = delete;
    UtVideoEncoder& operator=(const UtVideoEncoder&) = delete;

    const std::vector<uint8_t>& extra_data() const { return extra_; }

    // The result is valid until the next call
    const std::vector<uint8_t>& encode(const uint8_t* bgra, uint32_t linesize);

private:
    static constexpr int kPlanes = 3;

    struct Slice {
        uint32_t first_row = 0, end_row = 0;
        std::vector<uint8_t> residual[kPlanes];
        uint32_t counts[kPlanes][256]{};
        std::vector<uint32_t> bits[kPlanes];
        size_t words[kPlanes]{};
    };

    void for_each_slice(const std::function<void(Slice&)>& job);
    void work();

    uint32_t width_, height_;
    std::vector<Slice> slices_;
    std::vector<uint8_t> extra_, packet_;

    std::vector<std::thread> threads_;
    std::mutex mutex_;
    std::condition_variable start_, done_;
    const std::function<void(Slice&)>* job_ = nullptr;
    size_t next_ = 0, finished_ = 0;
    bool quit_ = false;
};
