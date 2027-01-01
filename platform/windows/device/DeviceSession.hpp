// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Stage 4.4.1: host-device lifecycle on top of the Stage 4.1 VirtualDevice
// contract. No JUCE or Windows types here, so the same session logic runs in
// the Linux and Windows CTest with a scripted backend.

#include "Trace.hpp"
#include "../VirtualDevice.hpp"
#include "DeviceTimeline.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace jamroom::audio::windows_lab {

// Explicit output endpoint and requested format. A zero rate or buffer asks
// the driver for its current value; the negotiated value is then reported and
// checked, never assumed to be 128 or 256.
struct DeviceRequest {
    std::string output;
    unsigned rate{};
    int buffer{};
    // Stage 4.5.4a: the first of the two output channels (0: outputs 0-1).
    // The backend opens exactly that pair; the callback still sees 2 channels.
    int firstOutput{};
    // Stage 4.5.4b: capture channels on the same device (full duplex): 0
    // (default) opens no input, as before; 1 or 2 open exactly the channels
    // firstInput.. of the same device, driver and lifetime as the output.
    int inputs{};
    int firstInput{};
    // The capture endpoint's name. Empty: the output's name (ASIO: one driver
    // for both). WASAPI capture is a separate endpoint with its own name.
    std::string input;
};

// What the driver actually opened. Inputs only when DeviceRequest::inputs > 0.
struct Negotiated {
    double rate{};
    int buffer{};
    int outputs{};          // Active output channels.
    bool exactOutputs{};    // Exactly the requested output pair is active.
    bool inputsClosed{};    // No input channel is active.
    int inputs{};           // 4.5.4b: active input channels.
    bool exactInputs{};     // 4.5.4b: exactly the requested input channels are active.
    bool bufferIsMost{};    // APR-010: callbacks are at most `buffer` long, perhaps never as long (a DAW).
};

enum class FormatCheck { ok, inputs, channels, rate, buffer, rateMismatch, bufferMismatch };

inline FormatCheck checkFormat(const DeviceRequest& request, const Negotiated& actual) noexcept {
    // An input opened without a request, or not exactly the requested ones.
    if (request.inputs == 0 ? !actual.inputsClosed : (actual.inputs != request.inputs || !actual.exactInputs))
        return FormatCheck::inputs;
    if (actual.outputs != 2 || !actual.exactOutputs) return FormatCheck::channels;
    if (!std::isfinite(actual.rate) || actual.rate < 8000 || actual.rate > 192000 ||
        std::floor(actual.rate) != actual.rate) return FormatCheck::rate;
    if (actual.buffer <= 0 || static_cast<std::size_t>(actual.buffer) > maxFrames) return FormatCheck::buffer;
    if (request.rate && double(request.rate) != actual.rate) return FormatCheck::rateMismatch;
    if (request.buffer && request.buffer != actual.buffer) return FormatCheck::bufferMismatch;
    return FormatCheck::ok;
}

// Sticky until close/open. The first reason wins.
enum class DeviceFault { none, stopped, error, disconnected, restarted, formatChanged, view, stalled };

// Calls from the device side. started/render/fault may arrive on the driver
// thread; fault may also arrive on the owner (message) thread.
class DeviceSink {
public:
    virtual void started(double rate, int buffer) noexcept = 0;
    virtual void render(float* const* outs, int channels, int frames) noexcept = 0;
    virtual void fault(DeviceFault reason) noexcept = 0;
    // Stage 4.5.4b: the captured input of the same callback, called before
    // render() on the driver thread (full duplex). Default: ignored.
    virtual void capture(const float* const* ins, int channels, int frames) noexcept { (void)ins; (void)channels; (void)frames; }
    // Stage 4.5.5j.1: a backend whose callbacks are relayed (the DAW bridge)
    // may supply the time the real device callback was entered, on the
    // session clock, before capture()/render() of that callback. It is used
    // only for the device time axis (DeviceTimeline) and only if it is not
    // in the future and not older than the previous axis point; the block
    // deadline and every output gate keep using this callback's own entry
    // time. Direct backends (ASIO, WASAPI, virtual devices) never call it.
    virtual void entryTime(std::uint64_t us) noexcept { (void)us; }
protected:
    ~DeviceSink() = default;
};

// Owner-thread only. stop() returns after the last render call has left.
class DeviceBackend {
public:
    virtual ~DeviceBackend() = default;
    virtual std::vector<std::string> outputs() = 0;  // Rescans.
    // BL-023: what DeviceRequest::input may name. Rescans. Empty: none, or the backend has no such list.
    virtual std::vector<std::string> inputs() { return {}; }
    virtual bool open(const DeviceRequest& request, Negotiated& actual) = 0;  // Output 0-1 only.
    virtual bool start(DeviceSink& sink) = 0;
    virtual void stop() = 0;
    virtual void close() = 0;
};

// Fills the mono planes of the session's source slots (setSources; two by
// default) for `frames` samples and their ready flags. Runs on the driver thread: no
// allocation, locks, I/O or logging. A missing feed yields not-ready sources.
struct SourceFeed {
    void* data{};
    void (*fill)(void*, Packet&, std::size_t frames) noexcept{};
    // Optional, owner thread with the consumer quiescent: drop read state
    // before a new device generation starts.
    void (*reset)(void*) noexcept{};
    // Optional, owner thread, before reset: what the driver opened, not yet
    // started. False: it cannot be served, open() gives it back (callback).
    bool (*accept)(void*, const Negotiated&){};
};

enum class DeviceState { closed, open, faulted };

// Stage 4.5.2a: a reported delivery older than this (or than the stall limit,
// when set) no longer reads as current output. Status only; the callback
// gates decide physical output.
inline constexpr std::uint64_t statusFreshUs = 250000;
// callback: refused by SourceFeed::accept (the engine: its callbacks are too long).
enum class OpenError { none, busy, notListed, ambiguous, backend, format, prepare, start, callback };

// Stage 4.5.4b: where captured input goes, on the driver thread (no
// allocation, locks, I/O or logging). push gets the opened input channels;
// monitor may add the operator's local monitor to the copied output block
// before gate 2 (it must keep every sample within the output ceiling);
// reset runs on the owner thread before each open, with no callback running.
struct CaptureFeed {
    void* data{};
    void (*push)(void*, const float* const* ins, int channels, std::size_t frames) noexcept{};
    void (*monitor)(void*, float* left, float* right, std::size_t frames) noexcept{};
    void (*reset)(void*) noexcept{};
};

// BL-001 diagnostics: why an output that was delivering stopped delivering.
// Every one of them lasts until an explicit Recover (or a restart for a fault).
//  noReadySources - no participant had playable PCM in one callback
//  deadline       - a block was past its deadline (also in deadlineLocks())
//  stopped        - owner Stop, revoke, lost lease or permission
//  fault          - device fault; other: invalid block, timeline or context
enum class OutputEnd : std::uint8_t { none, noReadySources, deadline, stopped, fault, other };
inline constexpr std::size_t outputEnds = 6;
inline const char* outputEndName(OutputEnd e) noexcept {
    static const char* n[outputEnds]{"none", "no_ready_sources", "deadline", "stopped", "fault", "other"};
    return std::size_t(e) < outputEnds ? n[std::size_t(e)] : "?";
}

// One serialized owner thread (the JUCE message thread in the real adapter)
// calls everything except the DeviceSink methods. Output starts locked on
// every open and only an explicit recover command through EngineControl can
// unlock it. Faults never reopen or resume by themselves.
class DeviceSession final : private DeviceSink {
public:
    DeviceSession(DeviceBackend& backend, MonotonicClock clock, SourceFeed feed = {}) noexcept
        : backend_(backend), clock_(clock), feed_(feed), device_(clock) {}
    ~DeviceSession() { close(); }
    DeviceSession(const DeviceSession&) = delete;
    DeviceSession& operator=(const DeviceSession&) = delete;

    std::vector<std::string> list() const { return backend_.outputs(); }
    std::vector<std::string> listInputs() const { return backend_.inputs(); }  // ASIO: the same drivers as list()

    OpenError open(const DeviceRequest& request) {
        if (state_ != DeviceState::closed) return OpenError::busy;
        fault_.store(DeviceFault::none);
        format_ = FormatCheck::ok;
        // Exact, unique name from a fresh scan. No default or fallback endpoint.
        std::size_t matches = 0;
        if (!request.output.empty())
            for (const auto& name : backend_.outputs()) matches += name == request.output;
        if (!matches) return OpenError::notListed;
        if (matches > 1) return OpenError::ambiguous;
        Negotiated actual{};
        if (!backend_.open(request, actual)) {
            backend_.close();
            return OpenError::backend;
        }
        format_ = checkFormat(request, actual);
        if (format_ != FormatCheck::ok) {
            backend_.close();
            return OpenError::format;
        }
        if (feed_.accept && !feed_.accept(feed_.data, actual)) {
            backend_.close();
            return OpenError::callback;
        }
        // Capacity is the negotiated callback size; prepare always locks output.
        if (!device_.open(static_cast<unsigned>(actual.rate), static_cast<std::size_t>(actual.buffer), 2, sources_)) {
            backend_.close();
            return OpenError::prepare;
        }
        request_ = request;
        negotiated_ = actual;
        number_ = position_ = 0;
        delivering_ = false;
        held_.store(false, std::memory_order_relaxed);
        clearLevel();
        mixPeak_.store(0.f, std::memory_order_relaxed);
        clearMeters();
        starts_ = 0;
        if (feed_.reset) feed_.reset(feed_.data);
        if (capture_.reset) capture_.reset(capture_.data);
        delivered_.store(0);
        endsAtOpen_ = endsSeen();
        longGapUs_.store(0, std::memory_order_relaxed);
        lastRender_.store(clock_.now(clock_.data));
        closing_.store(false);
        running_.store(false);
        // Stage 4.5.3b: every open (restart, format change) is a new device time axis.
        if (timeline_) timeline_->begin(++timelineGeneration_, actual.rate);
        suppliedSet_ = false;
        lastAxisUs_ = 0;
        if (!backend_.start(*this) || !running_.load()) {
            closing_.store(true);
            backend_.stop();
            device_.close();
            backend_.close();
            return OpenError::start;
        }
        state_ = DeviceState::open;
        return OpenError::none;
    }

    // Explicit only. A new generation, new owner and handles, locked output.
    OpenError restart() {
        if (state_ == DeviceState::closed) return OpenError::busy;
        const auto request = request_;
        close();
        return open(request);
    }

    void close() noexcept {
        closing_.store(true);
        backend_.stop();          // Joins the last render call.
        running_.store(false);
        device_.close();          // Revokes the owner, shuts the core down.
        backend_.close();
        held_.store(false, std::memory_order_relaxed);
        clearMeters();
        state_ = DeviceState::closed;
    }

    // Owner thread: turn a recorded fault into a closed device. Output was
    // already silent from the fault onward. Returns the current state.
    DeviceState service() noexcept {
        if (const auto limit = stallUs_.load(); state_ == DeviceState::open && limit) {
            const auto last = lastRender_.load();  // Before now(): a concurrent callback may advance it.
            const auto now = clock_.now(clock_.data);
            if (now > last && now - last > limit) record(DeviceFault::stalled);
        }
        if (state_ == DeviceState::open && fault_.load() != DeviceFault::none) {
            closing_.store(true);
            backend_.stop();
            noteEnd(OutputEnd::fault, position_, clock_.now(clock_.data));  // no callback after the fault (joined)
            clearMeters();
            running_.store(false);
            device_.close();
            backend_.close();
            state_ = DeviceState::faulted;
        }
        return state_;
    }

    // Owner thread. Zero (default) disables the callback stall watchdog. With a
    // limit, a gap between callbacks (or since open) longer than it is a
    // sticky fault: seen by service() while stalled, or by the next callback
    // if the device resumes first. Output then needs restart and Recover.
    void setStallLimit(std::uint64_t us) noexcept { stallUs_.store(us); }

    DeviceState state() const noexcept { return state_; }
    DeviceFault fault() const noexcept { return fault_.load(); }
    FormatCheck formatCheck() const noexcept { return format_; }
    const Negotiated& negotiated() const noexcept { return negotiated_; }
    const DeviceRequest& request() const noexcept { return request_; }
    std::uint64_t handedOff() const noexcept { return handedOff_.load(); }
    // 4.5.5j.1: supplied entry times used for / rejected from the time axis.
    std::uint64_t axisSupplied() const noexcept { return axisSupplied_.load(); }
    std::uint64_t axisRejected() const noexcept { return axisRejected_.load(); }
    // 4.5.5j.1: blocks past their deadline that locked the output (until an
    // explicit Recover): in the core's callback or at either delivery gate.
    std::uint64_t deadlineLocks() const noexcept { return deadlineLocks_.load(); }
    std::uint64_t lockAfterUsMax() const noexcept { return lockAfterUsMax_.load(); }
    // BL-001 diagnostics (counted only; cumulative like silenced()): how often a
    // delivering output ended for this reason, and the latest end: its reason,
    // output frame and callback entry time (session clock, us).
    std::uint64_t outputEndCount(OutputEnd why) const noexcept {
        return std::size_t(why) < outputEnds ? ends_[std::size_t(why)].load(std::memory_order_relaxed) : 0;
    }
    OutputEnd lastOutputEnd() const noexcept { return lastEnd_.load(std::memory_order_acquire); }
    std::uint64_t lastOutputEndFrame() const noexcept { return lastEndFrame_.load(std::memory_order_relaxed); }
    std::uint64_t lastOutputEndUs() const noexcept { return lastEndUs_.load(std::memory_order_relaxed); }
    // Owner thread. Safety revision of the last block handed to the driver, 0
    // if the last callback ended silent, the device is not open or faulted, or
    // that delivery is older than the stall limit (statusFreshUs if unset).
    // For an owner reporting output state without driving the callback
    // (Stage 4.5.2 IPC); compare with revision(). Status only: it does not
    // recall PCM the driver already has.
    std::uint64_t deliveredRevision() const noexcept {
        if (state_ != DeviceState::open || fault_.load() != DeviceFault::none) return 0;
        const auto revision = delivered_.load();
        const auto at = deliveredAt_.load();
        const auto stall = stallUs_.load();
        const auto limit = stall ? stall : statusFreshUs;
        const auto now = clock_.now(clock_.data);
        if (now > at && now - at > limit) return 0;  // at > now: a callback stored after now().
        return revision;
    }
    // Any thread: the last callback handed PCM to the driver (open output, a
    // supply hold included). Stays true if the callbacks then stop.
    bool delivering() const noexcept { return delivered_.load() != 0; }
    // The same, and nothing has locked or stopped the output since.
    bool outputOpen() const noexcept { const auto r = delivered_.load(); return r != 0 && r == device_.revision() && fault_.load() == DeviceFault::none; }
    // BL-023, owner thread, status only (P2Engine::summary()).
    // Time since the last callback (since open() before the first), 0 if not open.
    std::uint64_t quietUs() const noexcept {
        if (state_ != DeviceState::open) return 0;
        const auto last = lastRender_.load();  // before now(), as in service()
        const auto now = clock_.now(clock_.data);
        return now > last ? now - last : 0;
    }
    // The last time since open() that callbacks stayed away for longer than
    // statusFreshUs and came back: for how long, and how long ago (0, 0: never).
    struct LongGap { std::uint64_t us{}, agoUs{}; };
    LongGap longGap() const noexcept {
        const auto us = longGapUs_.load(std::memory_order_relaxed), end = longGapEnd_.load(std::memory_order_relaxed);
        const auto now = clock_.now(clock_.data);
        return us ? LongGap{us, now > end ? now - end : 0} : LongGap{};
    }
    // Why the output that was open is not any more. none: it has not been open
    // since open(), or it is, or the next callback has yet to find out.
    OutputEnd endSinceOpen() const noexcept {
        if (state_ == DeviceState::open && delivered_.load()) return OutputEnd::none;  // stored after noteEnd()
        return endsSeen() != endsAtOpen_ ? lastOutputEnd() : OutputEnd::none;
    }
    // False: revoked, or no heartbeat for ownerWatchdogUs. Only opening the device again helps.
    bool owned() const noexcept { return device_.owned(); }
    std::uint64_t silenced() const noexcept { return silenced_.load(); }
    // Blocks copied into the driver buffer and zeroed again before returning.
    std::uint64_t zeroedAfterCopy() const noexcept { return zeroedAfterCopy_.load(); }

    Authority authority() const noexcept { return device_.authority(); }
    SourceHandle sourceA() const noexcept { return device_.sourceA(); }
    SourceHandle sourceB() const noexcept { return device_.sourceB(); }
    // Stage 4.5.5d: source slots (owner thread, before open; 1..packetSources,
    // default 2). Each slot is one Audio Core source of the personal mix.
    bool setSources(std::size_t n) noexcept {
        if (state_ != DeviceState::closed || n == 0 || n > packetSources) return false;
        sources_ = n;
        return true;
    }
    // APR-002 (docs/SUPPLY_HOLD.md): owner thread, before open. 0 ms: off (default).
    // fillMs (APR-006): that much of it may be concealment, at its start (at most 10 ms).
    bool setSupplyHold(unsigned ms, unsigned refill = 10, unsigned fillMs = 0) noexcept {
        if (state_ != DeviceState::closed) return false;
        device_.setSupplyHold(ms, refill, fillMs);
        return true;
    }
    // BL-049 (docs/LOUDNESS_BL049.md): owner thread, before open. Default off.
    bool setLimiter(bool on) noexcept {
        if (state_ != DeviceState::closed) return false;
        device_.setLimiter(on);
        return true;
    }
    // Of the blocks handed to the driver, frames whose mix was above the
    // ceiling, and frames the limiter turned down. Counted only.
    std::uint64_t overFrames() const noexcept { return overFrames_.load(std::memory_order_relaxed); }
    std::uint64_t reducedFrames() const noexcept { return reducedFrames_.load(std::memory_order_relaxed); }
    // The loudest the mix was, before the ceiling, in the last 1 to 2 s of played sound.
    float mixPeak() const noexcept { return mixPeak_.load(std::memory_order_relaxed); }
    // BL-023, any thread, measurement only: the loudest sample of the last 0.1 to 0.2 s, for
    // level bars. outputLevel: handed to the driver, after limiter and ceiling, without the
    // local monitor; 0 as soon as the output is locked. sourceLevel: of the slot's participant
    // as it arrived, before its gain, pan and mute, also while the output is locked. Both 0
    // after a fault and when closed. While the driver does not call they stay as they are;
    // when it calls again after statusFreshUs they begin anew.
    float outputLevel() const noexcept { return outLevel_.load(std::memory_order_relaxed); }
    float sourceLevel(std::size_t slot) const noexcept { return slot < packetSources ? sourceLevel_[slot].load(std::memory_order_relaxed) : 0.f; }
    // The output is open but without a source, waiting for the remote supply / how often
    // that began / frames spent so. Counted only.
    bool supplyHeld() const noexcept { return held_.load(std::memory_order_relaxed); }
    std::uint64_t supplyHolds() const noexcept { return holds_.load(std::memory_order_relaxed); }
    std::uint64_t supplyHeldFrames() const noexcept { return heldFrames_.load(std::memory_order_relaxed); }
    // APR-006: those of the held frames that were concealment, not silence.
    std::uint64_t supplyLeft() const noexcept { return device_.supplyLeft(); }  // driver thread (fill): frames the budget still allows
    std::uint64_t supplyFilledFrames() const noexcept { return filledFrames_.load(std::memory_order_relaxed); }
    std::size_t sources() const noexcept { return sources_; }
    SourceHandle source(std::size_t slot) const noexcept { return device_.source(slot); }
    std::uint64_t whoOf(std::size_t slot) const noexcept { return device_.whoOf(slot); }
    // 4.5.4c latency lab: core trace log (owner thread, before start; driver thread writes).
    void setTraceCore(trace::Log* log) noexcept { traceCore_.store(log); }
    std::uint64_t renewals(std::size_t s) const noexcept { return device_.renewals(s); }
    std::uint64_t revision() const noexcept { return device_.revision(); }
    Result submit(const Command& command) noexcept { return device_.submit(command); }
    // Keeps a transport's earlier receive time (wire queue) on this clock.
    Result submitAt(const Command& command, std::uint64_t receivedUs) noexcept {
        return device_.submitAt(command, receivedUs);
    }
    bool poll(Result& result) noexcept { return device_.poll(result); }
    bool heartbeat(Authority caller) noexcept { return device_.heartbeat(caller); }
    bool stop(Authority caller) noexcept { return device_.stop(caller); }
    bool revoke(Authority caller) noexcept { return device_.revoke(caller); }

    // Test seams, in callback order:
    //  render     - VirtualDevice beforeSubmit: after the mix, before its
    //               deadline and canDeliver checks.
    //  beforeCopy - after VirtualDevice returned submitted, before gate 1.
    //  afterCopy  - after the copy into the driver buffer, before gate 2.
    // Gates 1 and 2 repeat the fault, deadline and canDeliver checks. After
    // render() returns, JUCE converts or copies the buffer for the driver
    // (ASIO convertFromFloat, WASAPI copyBuffers); that PCM is not recalled.
    using Boundary = VirtualDevice::Boundary;
    // Stage 4.5.3b, owner thread, before open(): publish this device's frame
    // position and callback entry time (session clock) for AOO time tags.
    // Optional; status and gates do not depend on it.
    void setTimeline(DeviceTimeline* timeline) noexcept { timeline_ = timeline; }
    // Stage 4.5.4b, owner thread, before open(): captured input (request.inputs > 0).
    void setCapture(CaptureFeed feed) noexcept { capture_ = feed; }
    std::uint64_t captured() const noexcept { return captured_.load(); }
    void setBoundary(Boundary hook, void* data) noexcept { boundary_ = hook; boundaryData_ = data; }
    void setCopySeams(Boundary beforeCopy, Boundary afterCopy, void* data) noexcept {
        beforeCopy_ = beforeCopy;
        afterCopy_ = afterCopy;
        copyData_ = data;
    }
    //  handoff    - after gate 2 passed, before the delivery is recorded.
    void setHandoffSeam(Boundary hook, void* data) noexcept { handoff_ = hook; handoffData_ = data; }

private:
    void record(DeviceFault reason) noexcept {
        auto none = DeviceFault::none;
        fault_.compare_exchange_strong(none, reason);
    }

    void started(double rate, int buffer) noexcept override {
        // JUCE calls this again after its own sample-rate restart. Any second
        // start, or a format other than the negotiated one, is a fault.
        if (starts_++ || rate != negotiated_.rate || buffer != negotiated_.buffer) {
            record(starts_ > 1 ? DeviceFault::restarted : DeviceFault::formatChanged);
            return;
        }
        running_.store(true);
    }

    void fault(DeviceFault reason) noexcept override {
        if (reason == DeviceFault::stopped && closing_.load()) return;
        record(reason);
    }

    void entryTime(std::uint64_t us) noexcept override {
        suppliedUs_ = us;
        suppliedSet_ = true;
    }

    // Input of an open, running, fault-free device with exactly the opened
    // channels; anything else is dropped (the render of the same callback
    // records the fault).
    void capture(const float* const* ins, int channels, int frames) noexcept override {
        // The callback starts here in full duplex: the block deadline counts
        // the input work too (audit remediation; render() reads it).
        captureAt_ = clock_.now(clock_.data);
        captureSeen_ = true;
        if (!capture_.push) return;
        bool ok = running_.load() && fault_.load() == DeviceFault::none && ins && channels == negotiated_.inputs && frames > 0 &&
                  static_cast<std::size_t>(frames) <= maxFrames;
        for (int c = 0; ok && c < channels; ++c) ok = ins[c] != nullptr;
        if (!ok) {  // audit H1: an empty push marks this callback as not captured (no stale monitor PCM)
            capture_.push(capture_.data, nullptr, 0, 0);
            return;
        }
        capture_.push(capture_.data, ins, channels, static_cast<std::size_t>(frames));
        captured_.fetch_add(1, std::memory_order_relaxed);
    }

    static void silence(float* const* outs, int channels, int frames) noexcept {
        if (!outs || frames <= 0) return;
        for (int c = 0; c < channels; ++c)
            if (outs[c]) for (int i = 0; i < frames; ++i) outs[c][i] = 0.f;
    }

    void render(float* const* outs, int channels, int frames) noexcept override {
        const auto entry = clock_.now(clock_.data);
        const auto start = captureSeen_ && captureAt_ <= entry ? captureAt_ : entry;  // this callback's start
        captureSeen_ = false;
        const auto last = lastRender_.exchange(entry);
        if (number_ && entry > last && entry - last > statusFreshUs) {  // BL-023, status only
            longGapEnd_.store(entry, std::memory_order_relaxed);
            longGapUs_.store(entry - last, std::memory_order_relaxed);
            clearMeters();
        }
        if (const auto limit = stallUs_.load(std::memory_order_relaxed); limit && entry > last && entry - last > limit)
            record(DeviceFault::stalled);
        if (!running_.load() || fault_.load() != DeviceFault::none) {
            noteEnd(OutputEnd::fault, position_, entry);
            clearMeters();
            delivered_.store(0);
            silence(outs, channels, frames);
            silenced_.fetch_add(1);
            return;
        }
        if (!outs || channels != negotiated_.outputs || !outs[0] || !outs[1] || frames <= 0) {
            record(DeviceFault::view);
            noteEnd(OutputEnd::fault, position_, entry);
            clearMeters();
            delivered_.store(0);
            silence(outs, channels, frames);
            silenced_.fetch_add(1);
            return;
        }
        const auto n = static_cast<std::size_t>(frames);
        // Oversized callbacks reach VirtualDevice, which locks the core.
        packet_.stamp = {device_.authority().context, ++number_, position_, n};
        // The entry time is this callback's start: pair it with the frame
        // position before this callback (same boundary). Atomics only.
        // 4.5.5j.1: a supplied entry time (relayed callbacks) replaces it on
        // the axis only; `start` and the deadline above stay this callback's.
        std::uint64_t axisAt = entry;
        if (suppliedSet_) {
            if (suppliedUs_ <= entry && suppliedUs_ >= lastAxisUs_) {
                axisAt = suppliedUs_;
                axisSupplied_.fetch_add(1, std::memory_order_relaxed);
            } else {
                axisRejected_.fetch_add(1, std::memory_order_relaxed);
            }
            suppliedSet_ = false;
        }
        if (axisAt < lastAxisUs_) axisAt = lastAxisUs_;  // never backwards (a rejected point after supplied ones)
        lastAxisUs_ = axisAt;
        if (timeline_) timeline_->publish(position_, axisAt);
        position_ += n;
        for (std::size_t s = 0; s < sources_; ++s) { packet_.ready[s] = packet_.stereo[s] = false; packet_.fill[s] = 0; }
        packet_.supplyOut = false;
        packet_.outBefore = packet_.out = packet_.lost = 0;
        packet_.deadlineUs = start + n * 1000000ULL / static_cast<std::uint64_t>(negotiated_.rate);
        if (feed_.fill && n <= maxFrames) feed_.fill(feed_.data, packet_, n);
        const auto revision = device_.revision();
        const auto receipt = device_.callback(packet_, scratch_, boundary_, boundaryData_);
        // 4.5.4c latency lab: the common Audio Core mixed this callback.
        if (auto* tc = traceCore_.load(std::memory_order_relaxed)) tc->add(trace::nowNs(), number_, n);
        if (receipt.delivery == Delivery::submitted && beforeCopy_) beforeCopy_(copyData_);
        // 4.5.5j.1 (counted only): the core missed this block's deadline and stopped its output.
        if (receipt.delivery == Delivery::missedDeadline) noteLock(start);
        if (receipt.delivery != Delivery::submitted || !deliverable()) {
            auto why = receipt.delivery == Delivery::submitted ? refusal_ : endOf(receipt);
            // BL-010 (report only): stopped between two callbacks; that no
            // source was ready either (a supply hold) is not the reason.
            if (why == OutputEnd::noReadySources && delivered_.load() != revision) why = OutputEnd::stopped;
            noteEnd(why, packet_.stamp.firstFrame, entry);
            noteMeters(locked, n);
            delivered_.store(0);
            silence(outs, 2, frames);
            silenced_.fetch_add(1);
            return;
        }
        for (std::size_t i = 0; i < n; ++i) {
            outs[0][i] = scratch_.left[i];
            outs[1][i] = scratch_.right[i];
        }
        // 4.5.4b: optional local monitor, only on a block the core submitted, before gate 2.
        if (capture_.monitor) capture_.monitor(capture_.data, outs[0], outs[1], n);
        if (afterCopy_) afterCopy_(copyData_);
        // Last point this adapter controls: the driver has not read the buffer yet.
        if (!deliverable()) {
            noteEnd(refusal_, packet_.stamp.firstFrame, entry);
            noteMeters(locked, n);
            delivered_.store(0);
            silence(outs, 2, frames);
            silenced_.fetch_add(1);
            zeroedAfterCopy_.fetch_add(1);
            return;
        }
        if (handoff_) handoff_(handoffData_);
        // The revision the block was checked at: a Stop or revoke after gate 2
        // moves the core on, and must not make this block read as current.
        deliveredAt_.store(entry);
        delivered_.store(device_.checkedRevision());
        handedOff_.fetch_add(1);
        if (!delivering_) clearLevel();  // what was heard before a Stop or a lock is no advice any more
        delivering_ = true;
        const bool held = receipt.render == BlockStatus::held;
        if (held) {
            holds_.fetch_add(!held_.load(std::memory_order_relaxed), std::memory_order_relaxed);
            heldFrames_.fetch_add(n, std::memory_order_relaxed);
            filledFrames_.fetch_add(device_.filledFrames(), std::memory_order_relaxed);
        }
        held_.store(held, std::memory_order_relaxed);
        noteLevel(device_.lastAudio(), n);
        noteMeters(device_.lastAudio().outputPeak, n);
    }

    // BL-023 (measurement only). A window of 0.1 s and the one before it.
    struct Meter {
        float now{}, before{};
        float add(float peak, bool turn) noexcept {
            now = std::max(now, peak);
            const float shown = std::max(now, before);
            if (turn) before = std::exchange(now, 0.f);
            return shown;
        }
    };
    void clearMeters() noexcept {  // driver thread, or owner with no callback running
        outMeter_ = {};
        sourceMeter_ = {};
        meterOf_ = {};
        meterFrames_ = 0;
        outLevel_.store(0.f, std::memory_order_relaxed);
        for (auto& x : sourceLevel_) x.store(0.f, std::memory_order_relaxed);
    }
    static constexpr float locked = -1.f;
    void noteMeters(float out, std::size_t n) noexcept {  // driver thread. out: the peak, or locked
        const bool turn = (meterFrames_ += n) * 10 >= std::uint64_t(negotiated_.rate);
        if (turn) meterFrames_ = 0;
        if (out == locked) outMeter_ = {};
        outLevel_.store(outMeter_.add(std::max(out, 0.f), turn), std::memory_order_relaxed);
        const auto& meters = device_.lastAudio().meters;
        for (std::size_t s = 0; s < sources_; ++s) {
            const auto h = device_.source(s);  // the core's slot is not always this one
            if (std::exchange(meterOf_[s], h.incarnation) != h.incarnation) sourceMeter_[s] = {};  // somebody else now
            const bool its = h.incarnation && h.slot < meters.size() && meters[h.slot].source.incarnation == h.incarnation;
            sourceLevel_[s].store(sourceMeter_[s].add(its ? meters[h.slot].peak : 0.f, turn), std::memory_order_relaxed);
        }
    }

    // BL-049 (measurement only, driver thread).
    void clearLevel() noexcept {
        peakNow_ = peakBefore_ = 0.f;
        peakFrames_ = 0;
    }
    void noteLevel(const BlockReport& r, std::size_t n) noexcept {
        if (r.overFrames) overFrames_.fetch_add(r.overFrames, std::memory_order_relaxed);
        if (r.reducedFrames) reducedFrames_.fetch_add(r.reducedFrames, std::memory_order_relaxed);
        peakNow_ = std::max(peakNow_, r.mixPeak);
        mixPeak_.store(std::max(peakNow_, peakBefore_), std::memory_order_relaxed);
        if ((peakFrames_ += n) < std::uint64_t(negotiated_.rate)) return;
        peakBefore_ = std::exchange(peakNow_, 0.f);
        peakFrames_ = 0;
    }

    // BL-001 (diagnostics only, driver thread, atomics only): the first
    // callback without output after a delivered one, and why.
    static OutputEnd endOf(const Receipt& r) noexcept {
        if (r.delivery == Delivery::missedDeadline) return OutputEnd::deadline;
        if (r.delivery == Delivery::revoked) return OutputEnd::stopped;
        if (r.delivery != Delivery::silent) return OutputEnd::other;
        if (r.render == BlockStatus::noReadySources) return OutputEnd::noReadySources;
        return r.render == BlockStatus::locked || r.render == BlockStatus::notPermitted ? OutputEnd::stopped : OutputEnd::other;
    }
    std::uint64_t endsSeen() const noexcept {
        std::uint64_t n = 0;
        for (const auto& e : ends_) n += e.load(std::memory_order_relaxed);
        return n;
    }
    void noteEnd(OutputEnd why, std::uint64_t frame, std::uint64_t us) noexcept {
        if (!delivering_) return;
        delivering_ = false;
        held_.store(false, std::memory_order_relaxed);
        ends_[std::size_t(why)].fetch_add(1, std::memory_order_relaxed);
        lastEndFrame_.store(frame, std::memory_order_relaxed);
        lastEndUs_.store(us, std::memory_order_relaxed);
        lastEnd_.store(why, std::memory_order_release);
    }

    // Stop, revoke, owner lease and revision via canDeliver; device fault; and
    // the block deadline, whose miss locks output like VirtualDevice does.
    // 4.5.5j.1 (measurement only): a deadline lock and how far past its
    // callback's start (us) it was found.
    void noteLock(std::uint64_t start) noexcept {
        deadlineLocks_.fetch_add(1, std::memory_order_relaxed);
        const auto now = clock_.now(clock_.data);
        const auto late = now > start ? now - start : 0;
        if (late > lockAfterUsMax_.load(std::memory_order_relaxed)) lockAfterUsMax_.store(late, std::memory_order_relaxed);
    }
    bool deliverable() noexcept {
        refusal_ = OutputEnd::fault;
        if (fault_.load() != DeviceFault::none) return false;
        refusal_ = OutputEnd::deadline;
        if (clock_.now(clock_.data) >= packet_.deadlineUs) {
            device_.lockOutput();
            noteLock(packet_.deadlineUs - packet_.stamp.frames * 1000000ULL / static_cast<std::uint64_t>(negotiated_.rate));
            return false;
        }
        refusal_ = OutputEnd::stopped;  // meaningful only when this returns false
        return device_.stillDeliverable();
    }

    DeviceBackend& backend_;
    MonotonicClock clock_;
    SourceFeed feed_;
    CaptureFeed capture_{};
    std::uint64_t captureAt_{0};  // driver thread only: capture() entry of this callback
    bool captureSeen_{false};
    std::uint64_t suppliedUs_{0}, lastAxisUs_{0};  // driver thread only (4.5.5j.1)
    bool suppliedSet_{false};
    std::atomic<std::uint64_t> axisSupplied_{}, axisRejected_{}, deadlineLocks_{}, lockAfterUsMax_{};
    std::atomic<bool> held_{false};                      // APR-002
    std::atomic<std::uint64_t> holds_{}, heldFrames_{}, filledFrames_{};
    std::atomic<std::uint64_t> overFrames_{}, reducedFrames_{};  // BL-049
    std::atomic<float> mixPeak_{};
    float peakNow_{}, peakBefore_{};  // driver thread
    std::uint64_t peakFrames_{};
    std::atomic<float> outLevel_{};  // BL-023
    std::array<std::atomic<float>, packetSources> sourceLevel_{};
    Meter outMeter_{};  // driver thread
    std::array<Meter, packetSources> sourceMeter_{};
    std::array<std::uint64_t, packetSources> meterOf_{};
    std::uint64_t meterFrames_{};
    // BL-001 diagnostics
    bool delivering_{false};                 // driver thread: the previous callback was delivered
    OutputEnd refusal_{OutputEnd::none};     // driver thread: why deliverable() last refused
    std::array<std::atomic<std::uint64_t>, outputEnds> ends_{};
    std::atomic<std::uint64_t> lastEndFrame_{}, lastEndUs_{};
    std::atomic<OutputEnd> lastEnd_{OutputEnd::none};
    std::uint64_t endsAtOpen_{};                              // BL-023, owner
    std::atomic<std::uint64_t> longGapUs_{}, longGapEnd_{};  // BL-023, driver thread writes
    VirtualDevice device_;
    DeviceRequest request_{};
    Negotiated negotiated_{};
    FormatCheck format_{FormatCheck::ok};
    DeviceState state_{DeviceState::closed};
    Packet packet_{};
    std::size_t sources_{2};
    Output scratch_{};
    std::uint64_t number_{}, position_{};
    unsigned starts_{};
    Boundary boundary_{}, beforeCopy_{}, afterCopy_{}, handoff_{};
    void* boundaryData_{};
    void* copyData_{};
    void* handoffData_{};
    DeviceTimeline* timeline_{};
    std::uint64_t timelineGeneration_{};
    std::atomic<DeviceFault> fault_{DeviceFault::none};
    std::atomic<bool> running_{false}, closing_{false};
    std::atomic<std::uint64_t> captured_{};
    std::atomic<std::uint64_t> handedOff_{}, silenced_{}, zeroedAfterCopy_{}, lastRender_{}, delivered_{}, deliveredAt_{};
    std::atomic<trace::Log*> traceCore_{nullptr};
    std::atomic<std::uint64_t> stallUs_{};
};

} // namespace jamroom::audio::windows_lab
