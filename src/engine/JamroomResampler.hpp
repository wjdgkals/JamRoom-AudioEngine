// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// BL-016 (docs/RESAMPLER_BL016.md): the resampler of the patched AOO sink
// (cmake/AooPatch.cmake). Off (the default) it is AOO's own, which draws
// straight lines between the samples: with two device clocks apart, 16 kHz
// arrives 3.2 dB quieter on average and wavering. On, each sample comes from 16
// around it (SincTable.hpp).
//
// What counts what is queued is AOO's arithmetic, step for step: how much can be
// read and written, and so every decision about the stream, is the same either
// way. For the samples it needs ahead, the output is `delay` frames older.

#include "SincTable.hpp"
#include "common.hpp"

#include <algorithm>
#include <vector>

namespace jamroom {

// The interface of aoo::dynamic_resampler. `n` counts samples of all channels.
class Resampler {
public:
    void setup(std::int32_t nfrom, std::int32_t nto, std::int32_t srfrom, std::int32_t srto, std::int32_t nchannels, bool sinc) {
        sinc_ = sinc;
        if (!sinc_) { own_.setup(nfrom, nto, srfrom, srto, nchannels); return; }
        table_ = &SincTable::get();
        nchannels_ = std::max<std::int32_t>(1, nchannels);
        space_ = std::int32_t(std::max(nfrom, nto) * nchannels * 2.5);  // AOO_RESAMPLER_SPACE
        // Behind what can still be read: the frames before it, and one ahead.
        frames_ = space_ / nchannels_ + SincTable::taps + 1;
        // Each channel by itself, twice in a row: any `taps` frames lie together.
        buffer_.assign(std::size_t(nchannels_) * std::size_t(frames_) * 2, 0.f);
        clear();
    }
    void clear() {
        if (!sinc_) { own_.clear(); return; }
        std::fill(buffer_.begin(), buffer_.end(), 0.f);
        ratio_ = 1;
        rdpos_ = 0;
        wrpos_ = 0;
        balance_ = 0;
    }
    void update(double srfrom, double srto) {
        if (!sinc_) { own_.update(srfrom, srto); return; }
        ratio_ = srfrom == srto ? 1 : srto / srfrom;
    }
    std::int32_t write_available() { return sinc_ ? std::int32_t(double(space_) - balance_) : own_.write_available(); }
    std::int32_t read_available() { return sinc_ ? std::int32_t(balance_ * ratio_) : own_.read_available(); }
    void write(const aoo_sample* data, std::int32_t n) {
        if (!sinc_) { own_.write(data, n); return; }
        for (std::int32_t i = 0; i < n / nchannels_; ++i) {
            for (std::int32_t c = 0; c < nchannels_; ++c) put(c, float(data[i * nchannels_ + c]));
            if (++wrpos_ == frames_) wrpos_ = 0;
        }
        // The last sample read may lie a hair behind the last one written.
        for (std::int32_t c = 0; c < nchannels_; ++c) put(c, 0.f);
        balance_ += n;
    }
    void read(aoo_sample* data, std::int32_t n) {
        if (!sinc_) { own_.read(data, n); return; }
        const double incr = 1. / ratio_;
        for (std::int32_t i = 0; i < n; i += nchannels_) {
            const auto index = std::int32_t(rdpos_);
            // The window ends one frame after `index`, as AOO's own does.
            std::int32_t from = index + 2 - SincTable::taps;
            if (from < 0) from += frames_;
            for (std::int32_t c = 0; c < nchannels_; ++c)
                data[i + c] = table_->at(channel(c) + from, rdpos_ - double(index));
            rdpos_ += incr;
            if (rdpos_ >= double(frames_)) rdpos_ -= double(frames_);
        }
        balance_ -= n * incr;
    }

private:
    float* channel(std::int32_t c) noexcept { return buffer_.data() + std::size_t(c) * std::size_t(frames_) * 2; }
    void put(std::int32_t c, float v) noexcept { channel(c)[wrpos_] = channel(c)[wrpos_ + frames_] = v; }

    bool sinc_{};
    aoo::dynamic_resampler own_;
    const SincTable* table_{};
    std::vector<float> buffer_;
    std::int32_t nchannels_{1}, space_{}, frames_{}, wrpos_{};
    double rdpos_{}, balance_{}, ratio_{1};
};

}  // namespace jamroom
