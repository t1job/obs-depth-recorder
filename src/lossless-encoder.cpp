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

// Lossless RGB video through UtVideoEncoder, as an OBS encoder.

#include "depth-capture.h"
#include "utvideo.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <utility>
#include <vector>

const char* const kLosslessEncoderId = "depth_capture_lossless_encoder";

namespace {

struct LosslessEncoder {
    std::unique_ptr<UtVideoEncoder> video;
    bool match_gpu = false;
    int64_t keyframe_interval = 1;
    int64_t inputs = 0;
    int64_t last_restart = 0;  // the frame keyframes are counted from
    int64_t next_restart = -1;
    bool restart_on_update = false;
    bool restart = false;
    bool has_previous = false;
    int64_t previous_pts = 0;
};

void* create(obs_data_t* settings, obs_encoder_t* encoder) {
    auto* e = new LosslessEncoder();
    e->video = std::make_unique<UtVideoEncoder>(obs_encoder_get_width(encoder), obs_encoder_get_height(encoder));
    e->match_gpu = obs_data_get_bool(settings, "match_gpu");
    e->restart_on_update = obs_data_get_bool(settings, "restart_on_update");
    e->keyframe_interval = std::max<int64_t>(1, obs_data_get_int(settings, "keyframe_interval"));
    return e;
}

// OBS updates its encoder whenever it starts another output with it, and with it
// the whole encoder group, on the same frame. Some encoders begin with a new
// keyframe then. (Without this function OBS crashes.)
bool update(void* data, obs_data_t*) {
    auto* e = static_cast<LosslessEncoder*>(data);
    e->restart = e->restart_on_update;
    return true;
}

bool encode(void* data, encoder_frame* frame, encoder_packet* packet, bool* received) {
    auto* e = static_cast<LosslessEncoder*>(data);
    int64_t pts = frame->pts;
    int64_t index = e->inputs++;
    *received = false;
    if (e->restart) e->next_restart = index;
    e->restart = false;
    if (e->match_gpu) {
        std::swap(pts, e->previous_pts);
        --index;
        if (!e->has_previous) {
            e->has_previous = true;
            return true;
        }
    }
    if (e->next_restart >= 0 && index >= e->next_restart) {
        e->last_restart = e->next_restart;
        e->next_restart = -1;
    }
    const auto& encoded = e->video->encode(frame->data[0], frame->linesize[0]);
    packet->data = const_cast<uint8_t*>(encoded.data());
    packet->size = encoded.size();
    packet->type = OBS_ENCODER_VIDEO;
    packet->pts = packet->dts = pts;
    packet->keyframe = (index - e->last_restart) % e->keyframe_interval == 0;
    *received = true;
    return true;
}

obs_encoder_info make_info() {
    obs_encoder_info info{};
    info.id = kLosslessEncoderId;
    info.type = OBS_ENCODER_VIDEO;
    info.codec = "utvideo";
    info.caps = OBS_ENCODER_CAP_INTERNAL;
    info.get_name = [](void*) { return "Depth Capture lossless RGB (Ut Video)"; };
    info.create = create;
    info.destroy = [](void* data) { delete static_cast<LosslessEncoder*>(data); };
    info.update = update;
    info.encode = encode;
    info.get_extra_data = [](void* data, uint8_t** extra, size_t* size) {
        const auto& e = static_cast<LosslessEncoder*>(data)->video->extra_data();
        *extra = const_cast<uint8_t*>(e.data());
        *size = e.size();
        return true;
    };
    info.get_video_info = [](void*, video_scale_info* v) {
        v->format = VIDEO_FORMAT_BGRA;
        v->range = VIDEO_RANGE_FULL;
        v->colorspace = VIDEO_CS_SRGB;
    };
    return info;
}

obs_encoder_info g_info = make_info();

} // namespace

void lossless_encoder_register() {
    obs_register_encoder(&g_info);
}

obs_encoder_t* lossless_encoder_create(const char* name, const LosslessOptions& options) {
    obs_data_t* s = obs_data_create();
    obs_data_set_bool(s, "match_gpu", options.match_gpu);
    obs_data_set_bool(s, "restart_on_update", options.restart_on_update);
    obs_data_set_int(s, "keyframe_interval", options.keyframe_interval);
    // OBS's muxer writes this to the file, byte-swapped; decoders need it
    obs_data_set_int(s, "codec_type", _byteswap_ulong(UtVideoEncoder::kFourCC));
    obs_encoder_t* encoder = obs_video_encoder_create(kLosslessEncoderId, name, s, nullptr);
    obs_data_release(s);
    return encoder;
}

// ---------------- color tags ----------------

namespace {

// One element of a Matroska file: id, size, contents
struct Element {
    uint32_t id = 0;
    size_t start = 0;
    size_t data = 0;
    size_t end = 0;
};

bool read_element(const std::vector<uint8_t>& b, size_t pos, size_t limit, Element& e) {
    const auto number = [&](bool keep_marker, uint64_t& value) {
        if (pos >= limit || b[pos] == 0) return false;
        int length = 1;
        while (!(b[pos] & (0x80 >> (length - 1)))) ++length;
        if (pos + length > limit) return false;
        value = keep_marker ? b[pos] : b[pos] & (0x7F >> (length - 1));
        for (int i = 1; i < length; ++i) value = value << 8 | b[pos + i];
        pos += length;
        return true;
    };
    uint64_t id = 0;
    uint64_t size = 0;
    e.start = pos;
    if (!number(true, id) || !number(false, size)) return false;
    e.id = static_cast<uint32_t>(id);
    e.data = pos;
    e.end = pos + static_cast<size_t>(std::min<uint64_t>(size, limit - pos));  // the segment goes on beyond what we read
    return true;
}

bool find_element(const std::vector<uint8_t>& b, size_t from, size_t to, uint32_t id, Element& e) {
    for (size_t pos = from; read_element(b, pos, to, e); pos = e.end) {
        if (e.id == id) return true;
    }
    return false;
}

uint32_t crc32(const uint8_t* data, size_t size) {
    uint32_t crc = ~0u;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) crc = crc >> 1 ^ (crc & 1 ? 0xEDB88320u : 0u);
    }
    return ~crc;
}

} // namespace

void lossless_remove_color_tags(const std::string& path) {
    std::fstream file(std::filesystem::path(std::u8string(path.begin(), path.end())),
                      std::ios::in | std::ios::out | std::ios::binary);
    std::vector<uint8_t> b(64 * 1024);
    file.read(reinterpret_cast<char*>(b.data()), static_cast<std::streamsize>(b.size()));
    b.resize(static_cast<size_t>(file.gcount()));
    file.clear();

    Element segment, tracks, crc, track, video, color;
    if (!find_element(b, 0, b.size(), 0x18538067, segment) ||
        !find_element(b, segment.data, segment.end, 0x1654AE6B, tracks) ||
        !find_element(b, tracks.data, tracks.end, 0xAE, track) ||
        !find_element(b, track.data, track.end, 0xE0, video) ||
        !find_element(b, video.data, video.end, 0x55B0, color) || color.end - color.start > 100) {
        DC_LOG(LOG_WARNING, "no color tags found in %s", path.c_str());
        return;
    }
    // Same length, but an element that means "nothing here"
    b[color.start] = 0xEC;
    b[color.start + 1] = static_cast<uint8_t>(0x80 | (color.end - color.start - 2));
    std::fill(b.begin() + color.start + 2, b.begin() + color.end, uint8_t{0});
    // The track list starts with a checksum of the rest of it
    if (read_element(b, tracks.data, tracks.end, crc) && crc.id == 0xBF && crc.end - crc.data == 4) {
        const uint32_t sum = crc32(&b[crc.end], tracks.end - crc.end);
        for (int i = 0; i < 4; ++i) b[crc.data + i] = static_cast<uint8_t>(sum >> (8 * i));
    }
    file.seekp(static_cast<std::streamoff>(tracks.start));
    file.write(reinterpret_cast<const char*>(&b[tracks.start]), static_cast<std::streamsize>(tracks.end - tracks.start));
}
