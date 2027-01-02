// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// BL-032: included by the patched AOO sink only (cmake/AooPatch.cmake). What a
// peer says of its stream comes from the network: these decide, before any
// memory is sized or written by it, whether it can be right. Else the message is
// ignored and the stream goes on as it was. Any thread, no allocation.

#include "aoo/aoo_pcm.h"
#include "common.hpp"

#include <cstring>

inline int jamroomPcmBytes(std::int32_t depth) noexcept {
    return depth == AOO_PCM_INT16 ? 2 : depth == AOO_PCM_INT24 ? 3 : depth == AOO_PCM_FLOAT32 ? 4 : depth == AOO_PCM_FLOAT64 ? 8 : 0;
}
inline bool jamroomFormatOk(const aoo_format& f, const char* settings, std::int32_t size) noexcept {
    return f.codec && !std::strcmp(f.codec, AOO_CODEC_PCM) && settings && size >= 4 && jamroomPcmBytes(aoo::from_bytes<std::int32_t>(settings)) &&
           f.nchannels >= 1 && f.nchannels <= 8 && f.blocksize >= 1 && f.blocksize <= 4096 && f.samplerate >= 8000 && f.samplerate <= 192000;
}
// The engine's peers use one id each; AOO keeps a source until its sink is freed.
inline constexpr int jamroomSourcesMax = 8;
template <class List> bool jamroomRoomForSource(List& sources) noexcept {
    int n = 0;
    for (auto it = sources.begin(); it != sources.end(); ++it) ++n;
    return n < jamroomSourcesMax;
}
// One part of a block of the stream's format (all blocks have the same size).
template <class Decoder> bool jamroomPacketOk(const Decoder& decoder, const aoo::data_packet& d) {
    aoo_format_storage s{};
    if (d.sequence < 0 || d.sequence == INT32_MAX || !decoder.get_format(s)) return false;
    // Not above 0: the format's own rate is taken. A sender's estimate of its rate is close to that.
    if (!(d.samplerate <= 2.0 * s.header.samplerate) || (d.samplerate > 0 && d.samplerate < 0.5 * s.header.samplerate)) return false;
    if (d.totalsize == 0) return d.size == 0;  // the sender left one out
    aoo_format_pcm f{};
    std::memcpy(&f, &s, sizeof f);
    const std::int64_t whole = std::int64_t(f.header.nchannels) * f.header.blocksize * jamroomPcmBytes(f.bitdepth);
    return d.totalsize == whole && d.data && d.size > 0 && d.nframes >= 1 && d.nframes <= 63 && d.framenum >= 0 && d.framenum < d.nframes &&
           (d.nframes > 1 || d.size == whole) && (std::int64_t(d.framenum) + 1) * d.size <= whole;
}
