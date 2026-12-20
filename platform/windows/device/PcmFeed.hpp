// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Stage 4.5.1: decoded receive PCM -> DeviceSession SourceFeed.
//
// Threads and ownership
//  - Producer: one non-RT thread that runs the SonoBus/AOO receive and decode
//    (processBlock) and copies each decoded mono block out of
//    RemotePeer::workBuffer. It never writes back to that buffer.
//  - Consumer: the device callback, through SourceFeed::fill. Lock-free,
//    allocation-free, no waits, no I/O.
//  - Owner: the DeviceSession owner thread. resetConsumer() only while the
//    consumer is quiescent (DeviceSession calls it before starting a device).
//
// Time axis: the device callback is the clock. Each source has its own
// producer timeline of fixed blocks (seq * blockFrames). The consumer keeps a
// read position on that timeline and advances it only by the frames it reads,
// so a frame is copied out at most once. No resampling: drift between the
// network sender clock and the device clock shows up as underrun (consumer
// waits) or as the latency cap (consumer skips ahead), each counted.
//
// Buffering: fixed slots of maxFrames floats per source, allocated with the
// feed. prefill and maxLatency are explicit per run; there is no default.

#include "DeviceSession.hpp"

#include <atomic>
#include <cstring>

namespace jamroom::audio::windows_lab {

inline constexpr std::size_t feedSlots = 32;

enum class Push { accepted, stale, duplicate, gap, overflow, invalid, pending };
enum class Take { ready, idle, priming, underrun, gap, resync, invalid };

struct FeedConfig {
    std::size_t prefillFrames{};   // Buffered frames required to start reading a stream.
    std::size_t maxLatencyFrames{}; // Above this, skip ahead to prefill (counted resync).
};

// Frames the consumer can always reach inside the 32-slot window, whatever
// the read position's offset within a block.
inline constexpr std::size_t feedCapacity(std::size_t blockFrames) noexcept {
    return (feedSlots - 1) * blockFrames;
}
// 0 < prefill <= maxLatency <= capacity. A device callback of n frames is
// served only if n <= maxLatency, so every take touches at most 33 blocks.
inline constexpr bool validFeed(const FeedConfig& c, std::size_t blockFrames) noexcept {
    return blockFrames && blockFrames <= maxFrames && c.prefillFrames &&
           c.prefillFrames <= c.maxLatencyFrames && c.maxLatencyFrames <= feedCapacity(blockFrames);
}

struct FeedCounters {
    // Producer side.
    std::uint64_t accepted{}, stale{}, duplicate{}, gaps{}, overflow{}, invalid{}, pending{};
    // Consumer side.
    std::uint64_t ready{}, idle{}, priming{}, underrun{}, missing{}, resync{}, skippedFrames{}, rejected{};
};

// Slot ownership. The consumer publishes a claim (generation, first block it
// may still read) in consumed_ before it reads any slot of that generation,
// and only raises it after it has finished with the blocks below. The
// producer writes block `seq` only when the claim is for its own generation
// (or no claim was ever made) and seq < claim + feedSlots, so a slot is never
// written while the consumer can read it. After begin(), pushes are `pending`
// until the consumer has released the previous generation; this happens on
// its next take.
//
// Within one generation the consumer never reads a frame below `floor_`, the
// end of what it has already read or skipped: a device restart, a gap or a
// latency resync can only move forward. A new generation is a new timeline.
class PcmRing {
public:
    // Producer, non-RT: start a new stream generation (reconnect, format
    // change). Earlier blocks become unreadable; earlier-generation pushes are
    // stale. Rejects a config that does not fit this block size.
    bool begin(std::uint64_t generation, std::size_t blockFrames, const FeedConfig& config) noexcept {
        if (generation <= generation_ || generation >= (1ULL << 24) || !validFeed(config, blockFrames))
            return false;
        generation_ = generation;
        block_ = blockFrames;
        hasNext_ = false;
        stream_.store(pack(generation, blockFrames), std::memory_order_seq_cst);
        return true;
    }

    // Producer: one decoded block. `mono` is only read.
    // Stage 4.5.4c: who is the participant the block belongs to (0: unknown);
    // the consumer reports it with each take (lastWho).
    Push push(std::uint64_t generation, std::uint64_t seq, const float* mono, std::size_t frames,
              std::uint64_t who = 0) noexcept {
        if (generation != generation_ || !generation_) return count(c_.stale, Push::stale);
        if (!mono || frames != block_ || seq >= (1ULL << 40) - 1) return count(c_.invalid, Push::invalid);
        if (hasNext_ && seq < next_) return count(c_.duplicate, Push::duplicate);
        const bool gap = hasNext_ && seq > next_;
        if (!hasNext_) first_ = seq;
        hasNext_ = true;
        next_ = seq + 1;
        if (gap) ++c_.gaps;
        // seq_cst pairs with the consumer's claim-then-recheck of stream_.
        const auto claim = consumed_.load(std::memory_order_seq_cst);
        if (gen(claim) && gen(claim) != generation) return drop(c_.pending, Push::pending);
        const auto floor = gen(claim) == generation && low(claim) > first_ ? low(claim) : first_;
        if (seq >= floor + feedSlots) return drop(c_.overflow, Push::overflow);
#ifdef JAMROOM_FEED_TEST_SEAM
        JAMROOM_FEED_TEST_SEAM(2);
#endif
        std::memcpy(slots_[seq % feedSlots].data(), mono, frames * sizeof(float));
        who_[seq % feedSlots].store(who, std::memory_order_relaxed);  // published by the tag below
        tags_[seq % feedSlots].store(pack(generation, seq + 1), std::memory_order_release);
        newest_.store(pack(generation, next_), std::memory_order_release);
        ++c_.accepted;
        return gap ? Push::gap : Push::accepted;
    }

    // Producer: frames written ahead of the consumer's claim.
    std::size_t ahead() const noexcept {
        if (!hasNext_) return 0;
        const auto claim = consumed_.load(std::memory_order_acquire);
        if (gen(claim) && gen(claim) != generation_) return 0;
        const auto floor = gen(claim) == generation_ && low(claim) > first_ ? low(claim) : first_;
        return next_ > floor ? (next_ - floor) * block_ : 0;
    }

    // Owner, consumer quiescent (device restart, same stream). Re-prime, but
    // never before the frames already read: the claim and floor are kept.
    void resetConsumer() noexcept {
        if (started_) floor_ = position_;
        started_ = false;
    }

    // Consumer (RT). Copies exactly `frames` samples or none; `out` is only
    // written on Take::ready. At most 33 block copies and 32 tag checks.
    Take take(float* out, std::size_t frames, const FeedConfig& config) noexcept {
        lastStart_ = 0;
        const auto stream = stream_.load(std::memory_order_seq_cst);
        if (!stream) return count(c_.idle, Take::idle);
        const auto generation = gen(stream);
        const auto block = static_cast<std::size_t>(low(stream));
        if (!validFeed(config, block) || !frames || frames > config.maxLatencyFrames)
            return count(c_.rejected, Take::invalid);
        if (generation != reading_) {
            if (reading_) ++c_.resync;
            // Release every slot of the earlier generation, then make sure the
            // producer has not moved on again before reading anything.
#ifdef JAMROOM_FEED_TEST_SEAM
            JAMROOM_FEED_TEST_SEAM(1);
#endif
            consumed_.store(pack(generation, 0), std::memory_order_seq_cst);
            reading_ = generation;
            started_ = read_ = false;
            position_ = floor_ = 0;
            if (stream_.load(std::memory_order_seq_cst) != stream) return count(c_.priming, Take::priming);
        }
        const auto newest = newest_.load(std::memory_order_acquire);
        if (gen(newest) != generation) return count(c_.priming, Take::priming);
        const std::uint64_t end = low(newest) * block;  // Exclusive frame index.
        if (started_ && end - position_ > config.maxLatencyFrames) {
            // Producer far ahead (device stalled, overflow, or sender clock faster).
            ++c_.resync;
            floor_ = position_;
            started_ = false;
        }
        if (!started_ && !restart(end, block, generation, config)) return count(c_.priming, Take::priming);
        if (position_ + frames > end) return count(c_.underrun, Take::underrun);
        std::uint64_t hole = 0;
        if (!copy(out, frames, block, generation, hole)) {
            // A block inside the window never arrived: skip past it, never back.
            ++c_.missing;
            floor_ = (hole + 1) * block;
            c_.skippedFrames += floor_ - position_;
            started_ = false;
            claim(generation, floor_, block);
            return Take::gap;
        }
        lastStart_ = position_ + 1;
        lastGeneration_ = generation;
        // The participant of the take's last frame: a take never plays a new
        // participant's frames under the previous one's mix (the previous
        // one's tail of at most one callback may take the new mix, ramped).
        lastWho_ = who_[((position_ + frames - 1) / block) % feedSlots].load(std::memory_order_relaxed);
        position_ += frames;
        floor_ = position_;
        read_ = true;
        claim(generation, position_, block);
        ++c_.ready;
        return Take::ready;
    }

    // Consumer-side observation for tests: first frame of the last ready take, +1.
    std::uint64_t lastStart() const noexcept { return lastStart_; }
    // Consumer-side observation: stream generation of the last ready take.
    std::uint64_t lastGeneration() const noexcept { return lastGeneration_; }
    // Consumer-side: participant of the last ready take (0: unknown).
    std::uint64_t lastWho() const noexcept { return lastWho_; }
    FeedCounters counters() const noexcept { return c_; }  // Read after joining threads.

private:
    static std::uint64_t pack(std::uint64_t g, std::uint64_t v) noexcept { return g << 40 | v; }
    static std::uint64_t gen(std::uint64_t x) noexcept { return x >> 40; }
    static std::uint64_t low(std::uint64_t x) noexcept { return x & ((1ULL << 40) - 1); }
    template <class T> static T count(std::uint64_t& n, T v) noexcept { ++n; return v; }
    // Producer: a dropped block still moves the stream end, so the consumer
    // sees how far behind it is and resynchronises instead of stalling.
    Push drop(std::uint64_t& n, Push v) noexcept {
        newest_.store(pack(generation_, next_), std::memory_order_release);
        return count(n, v);
    }
    // Consumer: it will read nothing below `frame` in this generation.
    void claim(std::uint64_t generation, std::uint64_t frame, std::size_t block) noexcept {
        consumed_.store(pack(generation, frame / block), std::memory_order_release);
    }

    // Start at end - prefill, not below floor_, if every block in [start, end)
    // is present. Otherwise move the claim up so the producer can refill.
    bool restart(std::uint64_t end, std::size_t block, std::uint64_t generation,
                 const FeedConfig& config) noexcept {
        const auto start = end > config.prefillFrames ? end - config.prefillFrames : 0;
        if (end < config.prefillFrames || start < floor_) {
            claim(generation, floor_, block);
            return false;
        }
        for (auto b = start / block; b * block < end; ++b)
            if (tags_[b % feedSlots].load(std::memory_order_acquire) != pack(generation, b + 1)) {
                claim(generation, start, block);
                return false;
            }
        if (read_) c_.skippedFrames += start - floor_;
        position_ = floor_ = start;
        started_ = true;
        claim(generation, start, block);
        return true;
    }

    bool copy(float* out, std::size_t frames, std::size_t block, std::uint64_t generation,
              std::uint64_t& hole) noexcept {
        std::size_t done = 0;
        while (done < frames) {
            const auto frame = position_ + done;
            const auto b = frame / block, offset = frame % block;
            if (tags_[b % feedSlots].load(std::memory_order_acquire) != pack(generation, b + 1)) {
                hole = b;
                return false;
            }
#ifdef JAMROOM_FEED_TEST_SEAM
            JAMROOM_FEED_TEST_SEAM(0);
#endif
            const auto n = std::min(block - offset, frames - done);
            std::memcpy(out + done, slots_[b % feedSlots].data() + offset, n * sizeof(float));
            done += n;
        }
        return true;
    }

    // Shared.
    std::array<std::array<float, maxFrames>, feedSlots> slots_{};
    std::array<std::atomic<std::uint64_t>, feedSlots> tags_{}, who_{};
    std::atomic<std::uint64_t> stream_{}, newest_{}, consumed_{};
    // Producer only.
    std::uint64_t generation_{}, next_{}, first_{};
    std::size_t block_{};
    bool hasNext_{};
    // Consumer only.
    std::uint64_t reading_{}, position_{}, floor_{}, lastStart_{}, lastGeneration_{}, lastWho_{};
    bool started_{}, read_{};
    // Split by side; each field is written by one thread only.
    FeedCounters c_{};
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
};

// Two mono sources for DeviceSession. The ready flags reflect delivery, not
// content: a decoded block of zeros is ready (silent playing), a missing or
// late block is not ready (core treats it as missing).
class PcmFeed {
public:
    explicit PcmFeed(FeedConfig config) noexcept : config_(config) {}
    // Producer, non-RT: new stream generation for one source; false for a
    // config that does not fit the block size.
    bool begin(int i, std::uint64_t generation, std::size_t blockFrames) noexcept {
        return ring_[i & 1].begin(generation, blockFrames, config_);
    }
    PcmRing& source(int i) noexcept { return ring_[i & 1]; }
    Take last(int i) const noexcept { return last_[i & 1]; }
    SourceFeed sourceFeed() noexcept { return {this, fill, reset}; }

private:
    static void fill(void* self, Packet& p, std::size_t n) noexcept {
        auto& f = *static_cast<PcmFeed*>(self);
        f.last_[0] = f.ring_[0].take(p.a.data(), n, f.config_);
        f.last_[1] = f.ring_[1].take(p.b.data(), n, f.config_);
        p.readyA = f.last_[0] == Take::ready;
        p.readyB = f.last_[1] == Take::ready;
        p.whoA = p.readyA ? f.ring_[0].lastWho() : 0;
        p.whoB = p.readyB ? f.ring_[1].lastWho() : 0;
    }
    static void reset(void* self) noexcept {
        auto& f = *static_cast<PcmFeed*>(self);
        f.ring_[0].resetConsumer();
        f.ring_[1].resetConsumer();
    }
    FeedConfig config_;
    PcmRing ring_[2];
    Take last_[2]{Take::idle, Take::idle};
};

} // namespace jamroom::audio::windows_lab
