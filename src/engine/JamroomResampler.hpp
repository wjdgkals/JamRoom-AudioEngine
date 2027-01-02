// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The resampler of the patched AOO sink (cmake/AooPatch.cmake), in place of
// aoo::dynamic_resampler. By default it draws straight lines between the samples,
// as AOO's own does: with two device clocks apart, 16 kHz arrives 3.2 dB quieter on
// average and wavering. With `sinc` (BL-016, docs/RESAMPLER_BL016.md), each sample
// comes from 16 around it (SincTable.hpp). Of a sender of a much higher rate they
// are as many as last as long, and what this device cannot play is filtered out
// (BL-036): it would be heard as another, lower sound.
//
// What counts what is queued is AOO's arithmetic, step for step: how much can be
// read and written, and so every decision about the stream, is the same as with
// AOO's own. For the samples it needs ahead, the output of `sinc` is taps / 2 - 1
// frames of the sender older. Only for a sender of a higher rate there is more room
// (BL-035): with AOO's the block that completes a read can fail to fit, and then
// nothing plays any more.
//
// BL-034: the last sample of a read can lie between the last frame written and the
// next one, which is not here yet (by up to 1 - srfrom / srto of a frame: 0.08 from
// 44.1 to 48 kHz, 0.0001 between two devices of the same rate). AOO took what its
// ring held there, 2.5 blocks old: a tick. Here a stream of a lower rate is read
// one of its frames later (0.02 ms), where both ends of the line are always here.
// At equal rates nothing is later: the last frame stands in for the next.

#include "SincTable.hpp"
#include "common.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace jamroom {

// The interface of aoo::dynamic_resampler. `n` counts samples of all channels.
class Resampler {
public:
    void setup(std::int32_t nfrom, std::int32_t nto, std::int32_t srfrom, std::int32_t srto, std::int32_t nchannels, bool sinc) {
        const bool folds = sinc && soundFolds(srfrom, srto);
        table_ = sinc && !folds ? &SincTable::get() : nullptr;
        taps_ = soundTaps(srfrom, srto);
        fold_.assign(folds ? std::size_t(taps_) * (FoldTable::phases + 1) : 0, 0.f);
        if (folds) FoldTable::get().spread(fold_.data(), taps_, std::max(double(srto) / srfrom, 2.0 * FoldTable::half / FoldTable::most));
        behind_ = !sinc && srfrom < srto;
        other_ = srfrom != srto;
        nchannels_ = std::max<std::int32_t>(1, nchannels);
        space_ = std::int32_t(std::max(nfrom, nto) * nchannels_ * 2.5);  // AOO_RESAMPLER_SPACE
        // BL-035: a read takes `need` frames. If one more block does not fit while
        // there is less than that, no read ever succeeds: AOO's space is too small
        // for a sender of a much higher rate (1.5 times with equal blocks).
        const auto need = std::int32_t(std::ceil(double(nto) * srfrom / std::max(1, srto) * 1.02)) + 1;  // 2 %: both clocks
        space_ = std::max(space_, (need + nfrom) * nchannels_);
        // Whole frames (AOO's ring ended within one if the block was odd: the
        // channels changed places). Behind what can still be read: the frames
        // before it, and one ahead.
        frames_ = (space_ + nchannels_ - 1) / nchannels_ + (sinc ? taps_ + 1 : 2);
        // Each channel by itself, twice in a row: any `taps_` frames lie together.
        buffer_.assign(std::size_t(nchannels_) * std::size_t(frames_) * 2, 0.f);
        clear();
    }
    void clear() {
        std::fill(buffer_.begin(), buffer_.end(), 0.f);
        ratio_ = 1;
        rdpos_ = 0;
        wrpos_ = 0;
        balance_ = 0;
    }
    void update(double srfrom, double srto) { ratio_ = srfrom == srto ? 1 : srto / srfrom; }
    std::int32_t write_available() { return std::int32_t(double(space_) - balance_); }
    std::int32_t read_available() { return std::int32_t(balance_ * ratio_); }
    // In samples of the sender, as the blocks before it are counted (BL-035: they
    // were taken for its own, whatever the two rates).
    std::int32_t queued() { return other_ ? std::int32_t(balance_) : read_available(); }
    void write(const aoo_sample* data, std::int32_t n) {
        const std::int32_t frames = n / nchannels_;
        if (frames <= 0) return;
        for (std::int32_t i = 0; i < frames; ++i) {
            for (std::int32_t c = 0; c < nchannels_; ++c) put(c, float(data[i * nchannels_ + c]));
            if (++wrpos_ == frames_) wrpos_ = 0;
        }
        // The last sample read may lie a hair behind the last one written.
        for (std::int32_t c = 0; c < nchannels_; ++c) put(c, table_ || !fold_.empty() ? 0.f : channel(c)[wrpos_ + frames_ - 1]);
        balance_ += n;
    }
    void read(aoo_sample* data, std::int32_t n) {
        const double incr = 1. / ratio_;
        for (std::int32_t i = 0; i < n; i += nchannels_) {
            const auto index = std::int32_t(rdpos_);
            const double fract = rdpos_ - double(index);
            if (table_ || !fold_.empty()) {
                // The window ends one frame after `index`, as the line does.
                std::int32_t from = index + 2 - taps_;
                if (from < 0) from += frames_;
                if (table_) {
                    for (std::int32_t c = 0; c < nchannels_; ++c) data[i + c] = table_->at(channel(c) + from, fract);
                } else {
                    const double p = fract * FoldTable::phases;
                    const int k = std::min(int(p), FoldTable::phases - 1);
                    const float* f = fold_.data() + std::size_t(k) * std::size_t(taps_);
                    for (std::int32_t c = 0; c < nchannels_; ++c) data[i + c] = SincTable::blend(channel(c) + from, f, f + taps_, std::size_t(taps_), float(p - k));
                }
            } else {
                const std::int32_t from = !behind_ ? index : index ? index - 1 : frames_ - 1;
                for (std::int32_t c = 0; c < nchannels_; ++c) {
                    const float* x = channel(c) + from;
                    const double a = x[0], b = x[1];
                    data[i + c] = aoo_sample(fract == 0 ? a : a + (b - a) * fract);
                }
            }
            rdpos_ += incr;
            if (rdpos_ >= double(frames_)) rdpos_ -= double(frames_);
        }
        balance_ -= n * incr;
    }

private:
    float* channel(std::int32_t c) noexcept { return buffer_.data() + std::size_t(c) * std::size_t(frames_) * 2; }
    void put(std::int32_t c, float v) noexcept { channel(c)[wrpos_] = channel(c)[wrpos_ + frames_] = v; }

    const SincTable* table_{};  // neither this nor the next: straight lines
    std::vector<float> fold_;   // a sender of a much higher rate: its filters
    std::int32_t taps_{};
    bool behind_{};             // read one frame later
    bool other_{};              // the sender's rate is another
    std::vector<float> buffer_;
    std::int32_t nchannels_{1}, space_{}, frames_{}, wrpos_{};
    double rdpos_{}, balance_{}, ratio_{1};
};

}  // namespace jamroom
