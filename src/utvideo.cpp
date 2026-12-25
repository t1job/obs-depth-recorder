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

#include "utvideo.h"

#include <algorithm>
#include <cstring>

namespace {

constexpr int kMaxLength = 24;  // bits; the format allows up to 32

// Huffman code lengths; 255 = unused
void code_lengths(const uint32_t* counts, uint8_t* lengths) {
    struct Node {
        uint64_t weight;
        int left, right;  // symbols are the nodes without children
    };
    for (int shift = 0;; ++shift) {
        std::vector<Node> nodes;
        std::vector<int> symbols, heap;
        nodes.reserve(512);
        for (int s = 0; s < 256; ++s) {
            if (!counts[s]) continue;
            heap.push_back(static_cast<int>(nodes.size()));
            symbols.push_back(s);
            // Flattening the counts is what shortens codes that got too long
            nodes.push_back({(static_cast<uint64_t>(counts[s]) >> shift) + 1, -1, -1});
        }
        const auto later = [&](int a, int b) {
            return nodes[a].weight != nodes[b].weight ? nodes[a].weight > nodes[b].weight : a > b;
        };
        std::make_heap(heap.begin(), heap.end(), later);
        const auto pop = [&] {
            std::pop_heap(heap.begin(), heap.end(), later);
            const int n = heap.back();
            heap.pop_back();
            return n;
        };
        while (heap.size() > 1) {
            const int a = pop(), b = pop();
            nodes.push_back({nodes[a].weight + nodes[b].weight, a, b});
            heap.push_back(static_cast<int>(nodes.size()) - 1);
            std::push_heap(heap.begin(), heap.end(), later);
        }

        std::vector<int> depth(nodes.size());
        for (size_t i = nodes.size(); i-- > symbols.size();) {  // parents come after their children
            depth[nodes[i].left] = depth[nodes[i].right] = depth[i] + 1;
        }
        std::memset(lengths, 255, 256);
        int longest = 0;
        for (size_t i = 0; i < symbols.size(); ++i) {
            lengths[symbols[i]] = static_cast<uint8_t>(depth[i]);
            longest = std::max(longest, depth[i]);
        }
        if (longest <= kMaxLength) return;
    }
}

// Ut Video numbers its codes from the longest to the shortest
void assign_codes(const uint8_t* lengths, uint32_t* codes) {
    uint32_t code = 0;
    for (int length = kMaxLength; length > 0; --length) {
        for (int s = 255; s >= 0; --s) {
            if (lengths[s] != length) continue;
            codes[s] = code >> (32 - length);
            code += 1u << (32 - length);
        }
    }
}

void put32(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

} // namespace

UtVideoEncoder::UtVideoEncoder(uint32_t width, uint32_t height) : width_(width), height_(height) {
    // Leave most of the processor to the game
    const uint32_t cores = std::max(2u, std::thread::hardware_concurrency());
    const uint32_t count = std::min({std::max(2u, cores / 2), 8u, height});
    slices_.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        slices_[i].first_row = height * i / count;
        slices_[i].end_row = height * (i + 1) / count;
        const size_t pixels = static_cast<size_t>(width) * (slices_[i].end_row - slices_[i].first_row);
        for (int p = 0; p < kPlanes; ++p) slices_[i].residual[p].resize(pixels);
    }

    extra_ = {0xF0, 0, 0, 1, 0, 0, 1, 0x18};         // encoder version, source format (RGB24)
    put32(extra_, 4);                                // size of the info after each frame
    put32(extra_, ((count - 1) << 24) | 1);          // slices, Huffman coded

    for (uint32_t i = 1; i < count; ++i) threads_.emplace_back([this] { work(); });
}

UtVideoEncoder::~UtVideoEncoder() {
    {
        std::lock_guard lock(mutex_);
        quit_ = true;
    }
    start_.notify_all();
    for (auto& t : threads_) t.join();
}

void UtVideoEncoder::work() {
    std::unique_lock lock(mutex_);
    for (;;) {
        start_.wait(lock, [this] { return quit_ || (job_ && next_ < slices_.size()); });
        if (quit_) return;
        const auto* job = job_;
        Slice& slice = slices_[next_++];
        lock.unlock();
        (*job)(slice);
        lock.lock();
        if (++finished_ == slices_.size()) done_.notify_one();
    }
}

void UtVideoEncoder::for_each_slice(const std::function<void(Slice&)>& job) {
    std::unique_lock lock(mutex_);
    job_ = &job;
    next_ = finished_ = 0;
    start_.notify_all();
    while (next_ < slices_.size()) {
        Slice& slice = slices_[next_++];
        lock.unlock();
        job(slice);
        lock.lock();
        ++finished_;
    }
    done_.wait(lock, [this] { return finished_ == slices_.size(); });
    job_ = nullptr;
}

const std::vector<uint8_t>& UtVideoEncoder::encode(const uint8_t* bgra, uint32_t linesize) {
    // Green, then blue and red relative to it; of each, the change from the pixel before
    for_each_slice([&](Slice& s) {
        std::memset(s.counts, 0, sizeof(s.counts));
        uint8_t prev[kPlanes] = {0x80, 0x80, 0x80};
        size_t i = 0;
        for (uint32_t y = s.first_row; y < s.end_row; ++y) {
            const uint8_t* px = bgra + static_cast<size_t>(y) * linesize;
            for (uint32_t x = 0; x < width_; ++x, ++i, px += 4) {
                const uint8_t v[kPlanes] = {px[1], static_cast<uint8_t>(px[0] - px[1] + 0x80),
                                            static_cast<uint8_t>(px[2] - px[1] + 0x80)};
                for (int p = 0; p < kPlanes; ++p) {
                    const uint8_t r = static_cast<uint8_t>(v[p] - prev[p]);
                    prev[p] = v[p];
                    s.residual[p][i] = r;
                    ++s.counts[p][r];
                }
            }
        }
    });

    uint8_t lengths[kPlanes][256];
    uint32_t codes[kPlanes][256]{};
    bool single[kPlanes]{};
    for (int p = 0; p < kPlanes; ++p) {
        uint32_t counts[256]{};
        for (const auto& s : slices_) {
            for (int v = 0; v < 256; ++v) counts[v] += s.counts[p][v];
        }
        code_lengths(counts, lengths[p]);  // a lone symbol gets length 0, as the format wants
        single[p] = std::count(counts, counts + 256, 0u) == 255;
        if (!single[p]) assign_codes(lengths[p], codes[p]);
    }

    for_each_slice([&](Slice& s) {
        for (int p = 0; p < kPlanes; ++p) {
            s.words[p] = 0;
            if (single[p]) continue;
            uint64_t bits = 0;
            for (int v = 0; v < 256; ++v) {
                if (s.counts[p][v]) bits += static_cast<uint64_t>(s.counts[p][v]) * lengths[p][v];
            }
            const size_t words = static_cast<size_t>((bits + 31) / 32);
            if (s.bits[p].size() < words) s.bits[p].resize(words + words / 8);
            uint32_t* out = s.bits[p].data();
            uint64_t acc = 0;
            int filled = 0;
            for (const uint8_t r : s.residual[p]) {
                acc = (acc << lengths[p][r]) | codes[p][r];
                filled += lengths[p][r];
                if (filled >= 32) {
                    filled -= 32;
                    *out++ = static_cast<uint32_t>(acc >> filled);
                }
            }
            if (filled) *out++ = static_cast<uint32_t>(acc << (32 - filled));
            s.words[p] = words;
        }
    });

    packet_.clear();
    for (int p = 0; p < kPlanes; ++p) {
        packet_.insert(packet_.end(), lengths[p], lengths[p] + 256);
        size_t end = 0;
        for (const auto& s : slices_) put32(packet_, static_cast<uint32_t>(end += s.words[p] * 4));
        for (const auto& s : slices_) {
            const auto* data = reinterpret_cast<const uint8_t*>(s.bits[p].data());
            packet_.insert(packet_.end(), data, data + s.words[p] * 4);
        }
    }
    put32(packet_, 1 << 8);  // predicted from the left
    return packet_;
}
