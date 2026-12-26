// SPDX-License-Identifier: GPL-3.0-or-later
#include "jamroom/audio_core.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <new>
#include <string_view>
#if defined(_MSC_VER)
#include <malloc.h>
#endif

namespace {
thread_local bool forbidHeap = false;

[[noreturn]] void allocationDetected() { std::abort(); }

void* allocate(std::size_t size) {
    if (forbidHeap) allocationDetected();
    if (auto* memory = std::malloc(size ? size : 1)) return memory;
    throw std::bad_alloc{};
}

void* allocateAligned(std::size_t size, std::size_t alignment) {
    if (forbidHeap) allocationDetected();
    const auto padded = ((size ? size - 1 : 0) / alignment + 1) * alignment;
#if defined(_MSC_VER)
    if (auto* memory = _aligned_malloc(padded, alignment)) return memory;
#else
    if (auto* memory = std::aligned_alloc(alignment, padded)) return memory;
#endif
    throw std::bad_alloc{};
}

void release(void* memory) noexcept {
    if (forbidHeap) allocationDetected();
    std::free(memory);
}

void releaseAligned(void* memory) noexcept {
    if (forbidHeap) allocationDetected();
#if defined(_MSC_VER)
    _aligned_free(memory);
#else
    std::free(memory);
#endif
}
}

void* operator new(std::size_t size) { return allocate(size); }
void* operator new[](std::size_t size) { return allocate(size); }
void* operator new(std::size_t size, std::align_val_t alignment) {
    return allocateAligned(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
    return allocateAligned(size, static_cast<std::size_t>(alignment));
}
void operator delete(void* memory) noexcept { release(memory); }
void operator delete[](void* memory) noexcept { release(memory); }
void operator delete(void* memory, std::size_t) noexcept { release(memory); }
void operator delete[](void* memory, std::size_t) noexcept { release(memory); }
void operator delete(void* memory, std::align_val_t) noexcept { releaseAligned(memory); }
void operator delete[](void* memory, std::align_val_t) noexcept { releaseAligned(memory); }
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept { releaseAligned(memory); }
void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept { releaseAligned(memory); }

namespace {
using namespace jamroom::audio;
constexpr Context firstContext{1, 1, 1};
constexpr double tau = 6.2831853071795864769;

#define CHECK(expression) do { if (!(expression)) { \
    std::cerr << __FILE__ << ':' << __LINE__ << " failed: " << #expression << '\n'; \
    std::exit(1); \
} } while (false)

void near(float sample, float expected) {
    CHECK(std::abs(sample - expected) <= 1e-7f);
}

struct Rig {
    Workspace workspace;
    AudioCore core;
    std::array<float, maxFrames> left{}, right{};
    Context context{firstContext};
    std::uint64_t block{}, frame{};

    explicit Rig(Limits limits = {}) {
        CHECK(core.prepare({48000}, limits, workspace, context));
    }
    BlockReport push(SourceBlockView sources, std::size_t n, OutputControl control = {true, 0}) {
        const BlockStamp stamp{context, ++block, frame, n};
        frame += n;
        return core.process(stamp, sources, {left.data(), right.data(), n}, control);
    }
    OutputControl recover() const { return {true, core.safetyRevision()}; }

    void silent(std::size_t n) const {
        for (std::size_t i = 0; i < n; ++i) CHECK(left[i] == 0.0f && right[i] == 0.0f);
    }
};

void monoGolden() {
    Rig rig;
    const auto id = rig.core.registerMono(0.5f);
    std::array<float, 4> pcm{0.25f, 0.25f, 0.25f, 0.25f};
    const SourceBlock source{id, pcm.data(), pcm.size(), true};
    const SourceBlockView view{&source, 1};

    auto report = rig.push(view, 4, rig.recover());
    CHECK(report.status == BlockStatus::rendered && report.stamp.number == 1 && report.outputWritten);
    // First block uses both the per-source gain interpolation and the recovery fade.
    constexpr std::array<float, 4> first{0.0078125f, 0.03125f, 0.0703125f, 0.125f};
    CHECK(rig.left[0] == first[0]);
    for (std::size_t i = 0; i < first.size(); ++i) {
        near(rig.left[i], first[i]);
        near(rig.right[i], first[i]);
    }
    near(report.meters[id.slot].peak, 0.25f);
    near(report.meters[id.slot].rms, 0.25f);
    near(report.meters[id.slot].postPeak, 0.125f);

    CHECK(rig.core.setMix(id, {1.0f, -0.5f, false}));
    CHECK(rig.push(view, 4).status == BlockStatus::rendered);
    // Center 0.5 -> target gains 0.75 L / 0.375 R.
    constexpr std::array<float, 4> left{0.140625f, 0.15625f, 0.171875f, 0.1875f};
    constexpr std::array<float, 4> right{0.1171875f, 0.109375f, 0.1015625f, 0.09375f};
    for (std::size_t i = 0; i < 4; ++i) {
        near(rig.left[i], left[i]);
        near(rig.right[i], right[i]);
    }

    CHECK(rig.core.setMix(id, {1.0f, -1.0f, false}));
    rig.push(view, 4);
    near(rig.left[3], 0.25f); near(rig.right[3], 0.0f);
    CHECK(rig.core.setMix(id, {0.5f, 1.0f, false}));
    rig.push(view, 4);
    near(rig.left[3], 0.0f); near(rig.right[3], 0.125f);
    CHECK(rig.core.setMix(id, {0.5f, 1.0f, true}));
    rig.push(view, 4);
    near(rig.right[0], 0.09375f); near(rig.right[3], 0.0f);
    rig.push(view, 4);
    rig.silent(4);
    CHECK((pcm == std::array<float, 4>{0.25f, 0.25f, 0.25f, 0.25f}));
}

void stop() {
    Rig rig;
    const auto id = rig.core.registerMono(1.0f);
    float samples[4]{0.25f, -0.25f, 0.25f, -0.25f};
    const SourceBlock source{id, samples, 4, true};
    const SourceBlockView view{&source, 1};
    CHECK(rig.push(view, 4).status == BlockStatus::locked);
    rig.silent(4);
    const auto first = rig.recover();
    CHECK(rig.push(view, 4, first).status == BlockStatus::rendered);
    CHECK(rig.left[3] == -0.25f);
    rig.core.stopOutput();
    CHECK(rig.push(view, 4, first).status == BlockStatus::locked);
    rig.silent(4);
    CHECK(rig.core.setMix(id, {1.0f, -1.0f, false}));
    CHECK(rig.push(view, 4).status == BlockStatus::locked);
    rig.silent(4);

    const auto beforeLoss = rig.recover();
    CHECK(rig.push(view, 4, {false, beforeLoss.recoverRevision}).status == BlockStatus::notPermitted);
    CHECK(rig.push(view, 4, beforeLoss).status == BlockStatus::locked);
    CHECK(rig.push(view, 4, rig.recover()).status == BlockStatus::rendered);
    CHECK(rig.left[3] == -0.25f && rig.right[3] == 0.0f);
    CHECK(rig.core.removeSource(id));
    const auto replacement = rig.core.registerMono(1.0f);
    CHECK(id.slot == replacement.slot && id.incarnation != replacement.incarnation);
    CHECK(!rig.core.setMix(id, {}));
    const SourceBlock next{replacement, samples, 4, true};
    CHECK(rig.push({&next, 1}, 4).status == BlockStatus::locked);
    rig.silent(4);
}

void isolatedTones() {
    constexpr std::size_t n = 128;
    Rig rig, control;
    auto a = rig.core.registerMono(1.0f), b = rig.core.registerMono(1.0f);
    auto reference = control.core.registerMono(1.0f);
    std::array<float, n> pcmA{}, pcmB{};
    for (std::size_t i = 0; i < n; ++i) {
        pcmA[i] = static_cast<float>(0.03 * std::sin(tau*997*i/48000));
        pcmB[i] = static_cast<float>(0.04 * std::sin(tau*1601*i/48000));
    }
    const auto copyA = pcmA, copyB = pcmB;
    CHECK(rig.core.setMix(a, {1.0f, -1.0f, false}));
    CHECK(rig.core.setMix(b, {1.0f, 1.0f, false}));
    CHECK(control.core.setMix(reference, {1.0f, 1.0f, false}));
    // Submit sources in reverse order, independently of slot and display ordering.
    const SourceBlock sources[]{{b, pcmB.data(), n, true}, {a, pcmA.data(), n, true}};
    const SourceBlock ref{reference, pcmB.data(), n, true};
    CHECK(rig.push({sources, 2}, n, rig.recover()).status == BlockStatus::rendered);
    CHECK(control.push({&ref, 1}, n, control.recover()).status == BlockStatus::rendered);
    for (auto mix : {Mix{1.0f, -1.0f, false}, Mix{0.33f, -1.0f, false}, Mix{1.0f, -1.0f, true}}) {
        CHECK(rig.core.setMix(a, mix));
        const auto report = rig.push({sources, 2}, n);
        const auto expected = control.push({&ref, 1}, n);
        CHECK(expected.status == BlockStatus::rendered);
        CHECK(report.status == BlockStatus::rendered && report.clampedSamples == 0);
        CHECK(std::memcmp(rig.right.data(), control.right.data(), n*sizeof(float)) == 0);
        CHECK(report.meters[b.slot].postPeak == expected.meters[reference.slot].postPeak);
    }
    CHECK(std::memcmp(pcmA.data(), copyA.data(), sizeof(pcmA)) == 0);
    CHECK(std::memcmp(pcmB.data(), copyB.data(), sizeof(pcmB)) == 0);
}

void formats() {
    Rig rig;
    auto id = rig.core.registerMono(1.0f);
    std::array<float, maxFrames> pcm;
    pcm.fill(0.25f);
    for (auto n : {1u, 127u, 128u, 256u, 1024u}) {
        const SourceBlock source{id, pcm.data(), n, true};
        CHECK(rig.push({&source, 1}, n, rig.block ? OutputControl{true, 0} : rig.recover()).status == BlockStatus::rendered);
        CHECK(rig.left[n-1] == 0.25f);
    }
    const auto oldToken = rig.recover();
    CHECK(rig.core.prepare({96000}, {1, 256}, rig.workspace, {1, 1, 2}));
    rig.context.format = 2;
    rig.block = rig.frame = 0;
    const SourceBlock old{id, pcm.data(), 4, true};
    CHECK(rig.push({&old, 1}, 4, oldToken).staleSources == 1);
    rig.silent(4);
    auto next = rig.core.registerMono(1.0f);
    const SourceBlock source{next, pcm.data(), 4, true};
    CHECK(rig.push({&source, 1}, 4, oldToken).status == BlockStatus::locked);
    CHECK(rig.push({&source, 1}, 4, rig.recover()).status == BlockStatus::rendered);
    rig.frame += 4;
    CHECK(rig.push({&source, 1}, 4, rig.recover()).status == BlockStatus::timelineDiscontinuity);
    rig.silent(4);
    CHECK(rig.push({&source, 1}, 4).status == BlockStatus::locked);
    CHECK(rig.push({&source, 1}, 4, rig.recover()).status == BlockStatus::rendered);

    const BlockStamp stale{firstContext, 100, 100, 4};
    const auto report = rig.core.process(stale, {&source, 1}, {rig.left.data(), rig.right.data(), 4}, rig.recover());
    CHECK(report.status == BlockStatus::staleContext);
    rig.silent(4);
    CHECK(rig.push({&source, 1}, 4).status == BlockStatus::locked);
    CHECK(!rig.core.prepare({7999}, {}, rig.workspace, {1, 1, 3}));
    CHECK(rig.push({&source, 1}, 4).status == BlockStatus::unprepared);
}

void aliases() {
    Rig rig;
    const auto id = rig.core.registerMono(1.0f);
    float original[6]{1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f};
    const float before[6]{1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f};
    const SourceBlock source{id, original, 4, true};
    const SourceBlockView view{&source, 1};
    const BlockStamp stamp{firstContext, 1, 0, 4};
    const auto invalid = [&](StereoOutputView out, SourceBlockView inputs) {
        const auto report = rig.core.process(stamp, inputs, out, rig.recover());
        CHECK(report.status == BlockStatus::invalidView && !report.outputWritten);
        CHECK(std::memcmp(original, before, sizeof(original)) == 0);
    };
    invalid({original, rig.right.data(), 4}, view);
    invalid({original + 2, rig.right.data(), 4}, view);
    invalid({rig.left.data(), rig.left.data() + 1, 4}, view);
    invalid({rig.left.data(), nullptr, 4}, view);
    invalid({rig.left.data(), rig.right.data(), 4}, {nullptr, 1});
    invalid({rig.left.data(), rig.right.data(), maxFrames+1}, view);
    CHECK(rig.push(view, 4).status == BlockStatus::locked);
    rig.silent(4);
}

void missingPcm() {
    Rig rig;
    const auto a = rig.core.registerMono(1.0f), b = rig.core.registerMono(1.0f);
    const auto nan = std::numeric_limits<float>::quiet_NaN();
    const auto inf = std::numeric_limits<float>::infinity();
    std::array<float, 4> samples{0.0f, nan, inf, -0.25f};
    const auto before = samples;
    float other[1]{0.5f};
    SourceBlock sources[]{{a, samples.data(), 4, true}, {b, other, 1, true}};
    CHECK(!rig.core.setMix(a, {nan, 0.0f, false}));
    CHECK(!rig.core.setMix(a, {1.0f, inf, false}));
    auto report = rig.push({sources, 2}, 4, rig.recover());
    CHECK(report.status == BlockStatus::rendered && report.missingSources == 1);
    CHECK(report.meters[a.slot].nonFiniteSamples == 2 && report.meters[a.slot].ready);
    CHECK(rig.left[0] == 0 && rig.left[1] == 0 && rig.left[2] == 0 && rig.left[3] == -0.25f);
    near(report.meters[a.slot].rms, 0.125f);
    CHECK(std::memcmp(samples.data(), before.data(), sizeof(before)) == 0);
    samples.fill(nan);
    CHECK(rig.push({sources, 2}, 4, rig.recover()).status == BlockStatus::noReadySources);
    rig.silent(4);
    samples.fill(0.0f);
    CHECK(rig.push({sources, 2}, 4).status == BlockStatus::locked);
    CHECK(rig.push({sources, 2}, 4, rig.recover()).status == BlockStatus::rendered);
    rig.silent(4);
    const SourceBlock duplicate[]{sources[0], sources[0]};
    CHECK(rig.push({duplicate, 2}, 4).status == BlockStatus::duplicateSource);
    rig.silent(4);
}

void bounds() {
    Rig rig;
    const auto max = std::numeric_limits<float>::max();
    const float input[2]{max, -max};
    std::array<SourceBlock, maxSources> sources{};
    for (auto& s : sources) {
        s = {rig.core.registerMono(1.0f), input, 2, true};
        CHECK(s.source.incarnation);
    }
    CHECK(!rig.core.registerMono(1.0f).incarnation);
    CHECK(!rig.core.setMix(sources[0].source, {1.01f, 0.0f, false}));
    CHECK(!rig.core.setMix(sources[0].source, {1.0f, -1.01f, false}));
    const auto result = rig.push({sources.data(), sources.size()}, 2, rig.recover());
    CHECK(result.status == BlockStatus::rendered && result.clampedSamples == 4);
    CHECK(result.outputPeak == outputCeiling);
    CHECK(rig.left[0] == outputCeiling && rig.left[1] == -outputCeiling);
    CHECK(rig.right[0] == outputCeiling && rig.right[1] == -outputCeiling);
    CHECK(std::isfinite(result.meters[0].rms));
}

// APR-002: 16 frames of hold, given back 1 frame per 4 played.
void supplyHold() {
    Rig rig;
    const float pcm[4]{0.25f, 0.25f, 0.25f, 0.25f};
    const SourceBlock on{rig.core.registerMono(1.0f), pcm, 4, true};
    const SourceBlock off{on.source, pcm, 4, false};
    const OutputControl out{true, 0, true}, plain{true, 0, false};
    const auto play = [&] { return rig.push({&on, 1}, 4).status; };
    const auto lose = [&](OutputControl c) {
        const auto s = rig.push({&off, 1}, 4, c);
        rig.silent(4);
        return s.status;
    };
    // Off by default: locks at once.
    CHECK(rig.push({&on, 1}, 4, rig.recover()).status == BlockStatus::rendered);
    CHECK(lose(out) == BlockStatus::noReadySources && play() == BlockStatus::locked);
    rig.core.setSupplyHold({16, 4});
    // Never opens or holds a locked output.
    CHECK(lose(out) == BlockStatus::noReadySources);
    CHECK(play() == BlockStatus::locked);
    CHECK(rig.push({&on, 1}, 4, rig.recover()).status == BlockStatus::rendered);
    // Held without a new revision; back at once, ramping from silence.
    const auto revision = rig.core.safetyRevision();
    CHECK(lose(out) == BlockStatus::held && lose(out) == BlockStatus::held);
    CHECK(rig.core.safetyRevision() == revision && play() == BlockStatus::rendered);
    CHECK(rig.left[0] == 0.0625f && rig.left[3] == 0.25f);
    // 8 used, 1 given back: only two more blocks fit (4 + 4 + 7 = 15), then it locks for good.
    CHECK(lose(out) == BlockStatus::held && lose(out) == BlockStatus::held);
    CHECK(lose(out) == BlockStatus::noReadySources && play() == BlockStatus::locked);
    // An explicit recovery starts with the whole budget: 4 blocks, not 5.
    CHECK(rig.push({&on, 1}, 4, rig.recover()).status == BlockStatus::rendered);
    for (int i = 0; i < 4; ++i) CHECK(lose(out) == BlockStatus::held);
    CHECK(lose(out) == BlockStatus::noReadySources && play() == BlockStatus::locked);
    // Steady playing gives it all back: 16 frames x 4.
    CHECK(rig.push({&on, 1}, 4, rig.recover()).status == BlockStatus::rendered);
    for (int i = 0; i < 4; ++i) CHECK(lose(out) == BlockStatus::held);
    for (int i = 0; i < 16; ++i) CHECK(play() == BlockStatus::rendered);
    for (int i = 0; i < 4; ++i) CHECK(lose(out) == BlockStatus::held);
    CHECK(play() == BlockStatus::rendered);
    // Not a supply outage (participant gone), permission lost, Stop while held.
    CHECK(lose(plain) == BlockStatus::noReadySources && play() == BlockStatus::locked);
    CHECK(rig.push({&on, 1}, 4, rig.recover()).status == BlockStatus::rendered);
    CHECK(lose({false, 0, true}) == BlockStatus::notPermitted && play() == BlockStatus::locked);
    CHECK(rig.push({&on, 1}, 4, rig.recover()).status == BlockStatus::rendered);
    CHECK(lose(out) == BlockStatus::held);
    rig.core.stopOutput();
    CHECK(play() == BlockStatus::locked);
    rig.silent(4);
    // Stop first, then the outage.
    CHECK(rig.push({&on, 1}, 4, rig.recover()).status == BlockStatus::rendered);
    rig.core.stopOutput();
    CHECK(lose(out) == BlockStatus::noReadySources && play() == BlockStatus::locked);
}

// BL-015: a source with two sides. Beside a mono one it changes nothing of that.
void stereo() {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    {
        Rig rig;
        const auto two = rig.core.registerMono(0.5f), one = rig.core.registerMono(1.0f);
        const float l[4]{0.25f, 0.25f, 0.25f, 0.25f}, r[4]{-0.125f, -0.125f, -0.125f, -0.125f}, m[4]{0.0625f, 0.0625f, 0.0625f, 0.0625f}, none[4]{};
        const auto play = [&](const float* left, const float* right, float wantLeft, float wantRight, OutputControl c = {true}) {
            const SourceBlock s[2]{{two, left, 4, true, 0, right}, {one, m, 4, true}};
            const auto report = rig.push({s, 2}, 4, c);
            CHECK(report.status == BlockStatus::rendered);
            near(rig.left[3], wantLeft);
            near(rig.right[3], wantRight);
            return report;
        };
        // No centre law: at the centre each side is what it was.
        const auto report = play(l, r, 0.3125f, -0.0625f, rig.recover());
        CHECK(report.meters[two.slot].peak == 0.25f);
        near(report.meters[two.slot].rms, std::sqrt((0.0625f + 0.015625f) / 2));
        // Nothing of one side on the other.
        play(l, none, 0.3125f, 0.0625f);
        play(l, none, 0.3125f, 0.0625f);
        for (int i = 0; i < 4; ++i) CHECK(rig.right[i] == 0.0625f);
        play(none, r, 0.0625f, -0.0625f);
        // The pan is a balance, ramped as for a mono source.
        CHECK(rig.core.setMix(two, {1.f, 0.5f, false}));
        play(l, r, 0.1875f, -0.0625f);
        CHECK(rig.left[0] > rig.left[3]);
        CHECK(rig.core.setMix(two, {0.5f, -1.f, false}));
        play(l, r, 0.1875f, 0.0625f);
        CHECK(rig.core.setMix(two, {1.f, 0.f, true}));
        play(l, r, 0.0625f, 0.0625f);
        CHECK(rig.core.setMix(two, {}));
        play(l, r, 0.3125f, -0.0625f);
        // The same source as mono again.
        play(l, nullptr, 0.0625f + 0.125f, 0.0625f + 0.125f);
        // Each side has its own samples that are none.
        const float bad[4]{nan, 0.25f, nan, 0.25f}, worse[4]{nan, nan, nan, nan};
        play(l, r, 0.3125f, -0.0625f);
        CHECK(play(bad, r, 0.3125f, -0.0625f).meters[two.slot].nonFiniteSamples == 2);
        CHECK(rig.left[0] == 0.0625f && rig.right[0] == -0.0625f);
        CHECK(play(l, worse, 0.3125f, 0.0625f).meters[two.slot].ready);
        CHECK(!play(worse, worse, 0.0625f, 0.0625f).meters[two.slot].ready);
        // The ceiling holds on each side alone.
        const float loud[4]{9.f, 9.f, 9.f, 9.f};
        play(l, r, 0.3125f, -0.0625f);
        play(l, r, 0.3125f, -0.0625f);
        play(l, loud, 0.3125f, outputCeiling);
        play(loud, r, outputCeiling, -0.0625f);
    }
    // The right plane is checked like the other one: not the output, not too long.
    for (int side = 0; side < 2; ++side) {
        Rig rig;
        const auto id = rig.core.registerMono(1.0f);
        const float l[4]{0.25f, 0.25f, 0.25f, 0.25f};
        const SourceBlock s{id, l, 4, true, 0, (side ? rig.right : rig.left).data() + 2};
        CHECK(rig.push({&s, 1}, 4, rig.recover()).status == BlockStatus::invalidView);
    }
}

// APR-006: the first 6 frames of an outage may carry concealment.
void supplyFill() {
    Rig rig;
    const float pcm[4]{0.25f, 0.25f, 0.25f, 0.25f}, tail[4]{0.2f, 0.2f, 0.2f, 0.2f};
    const auto id = rig.core.registerMono(1.0f);
    const SourceBlock on{id, pcm, 4, true}, off{id, tail, 4, false}, fill{id, tail, 4, false, 4};
    const OutputControl out{true, 0, true};
    const auto play = [&](OutputControl c = {true}) { return rig.push({&on, 1}, 4, c).status; };
    const auto lose = [&](const SourceBlock& s, std::size_t sounding, OutputControl c, float level = 0.2f) {
        const auto r = rig.push({&s, 1}, 4, c);
        CHECK(r.filledFrames == sounding && r.missingSources == 1 && !r.meters[id.slot].ready);
        for (std::size_t i = 0; i < 4; ++i) CHECK(rig.left[i] == (i < sounding ? level : 0.f) && rig.right[i] == rig.left[i]);
        return r.status;
    };
    // Without a hold it is not heard, and the output locks as ever.
    CHECK(play(rig.recover()) == BlockStatus::rendered);
    CHECK(lose(fill, 0, out) == BlockStatus::noReadySources && play() == BlockStatus::locked);
    // A hold alone stays silent.
    rig.core.setSupplyHold({16, 4});
    CHECK(play(rig.recover()) == BlockStatus::rendered);
    CHECK(lose(fill, 0, out) == BlockStatus::held);
    rig.core.setSupplyHold({16, 4, 6});
    // It never opens an output.
    rig.core.stopOutput();
    CHECK(lose(fill, 0, rig.recover()) == BlockStatus::noReadySources);
    CHECK(play(rig.recover()) == BlockStatus::rendered);
    // 6 frames, then silence, the budget running as without it: 4 blocks.
    CHECK(lose(fill, 4, out) == BlockStatus::held && lose(fill, 2, out) == BlockStatus::held);
    CHECK(lose(fill, 0, out) == BlockStatus::held && lose(fill, 0, out) == BlockStatus::held);
    CHECK(lose(fill, 0, out) == BlockStatus::noReadySources && play() == BlockStatus::locked);
    CHECK(lose(fill, 0, out) == BlockStatus::noReadySources);
    // A return after the core cut the concealment off is one from silence.
    CHECK(play(rig.recover()) == BlockStatus::rendered);
    CHECK(lose(fill, 4, out) == BlockStatus::held && lose(fill, 2, out) == BlockStatus::held && lose(fill, 0, out) == BlockStatus::held);
    CHECK(play() == BlockStatus::rendered && rig.left[0] == 0.0625f);
    rig.core.stopOutput();
    // Only a block that plays makes a new outage; there is no new budget.
    CHECK(play(rig.recover()) == BlockStatus::rendered);
    CHECK(lose(fill, 4, out) == BlockStatus::held && lose(off, 0, out) == BlockStatus::held);
    CHECK(play() == BlockStatus::rendered);
    CHECK(rig.left[0] == 0.0625f && rig.left[3] == 0.25f);  // back from silence
    CHECK(lose(fill, 4, out) == BlockStatus::held);
    CHECK(play() == BlockStatus::rendered);
    CHECK(rig.left[0] == 0.25f);  // back from concealment: the caller cross-fades
    CHECK(lose(fill, 4, out) == BlockStatus::held && play() == BlockStatus::rendered);
    CHECK(lose(fill, 0, out) == BlockStatus::noReadySources);  // 16 used, 3 given back: 13 + 4 is too much
    // What was out at the end of the block before counts, for both limits: 3 + 4 + 4 + 4 = 15 of 16.
    CHECK(play(rig.recover()) == BlockStatus::rendered && rig.core.supplyLeft() == 16);
    CHECK(play({true, 0, false, 0, 3}) == BlockStatus::rendered && rig.core.supplyLeft() == 13);
    CHECK(lose(fill, 3, {true, 0, true, 3}) == BlockStatus::held && lose(fill, 0, {true, 0, true, 3}) == BlockStatus::held);
    CHECK(lose(fill, 0, out) == BlockStatus::held && lose(fill, 0, out) == BlockStatus::noReadySources);
    // Blocks that play in part never lock, but they use the budget up; lost
    // blocks leave it as it is, whole ones refill it.
    CHECK(play(rig.recover()) == BlockStatus::rendered);
    for (int i = 0; i < 20; ++i) CHECK(play({true, 0, false, 0, 2}) == BlockStatus::rendered);
    CHECK(rig.core.supplyLeft() == 0);
    CHECK(play({true, 0, false, 0, 0, 4}) == BlockStatus::rendered && rig.core.supplyLeft() == 0);
    CHECK(play() == BlockStatus::rendered && rig.core.supplyLeft() == 1);
    CHECK(lose(fill, 0, out) == BlockStatus::noReadySources);
    // Stop, permission lost, participant gone: silent at once.
    for (int how = 0; how < 3; ++how) {
        CHECK(play(rig.recover()) == BlockStatus::rendered && lose(fill, 4, out) == BlockStatus::held);
        if (how == 0) rig.core.stopOutput();
        const auto s = lose(fill, 0, how == 1 ? OutputControl{false, 0, true} : how == 2 ? OutputControl{true, 0, false} : out);
        CHECK(s == (how == 1 ? BlockStatus::notPermitted : BlockStatus::noReadySources) && play() == BlockStatus::locked);
    }
    // The personal mix and the ceiling apply; what is no number is skipped.
    const float odd[4]{2.0f, std::numeric_limits<float>::quiet_NaN(), -2.0f, std::numeric_limits<float>::infinity()};
    const SourceBlock bad{id, odd, 4, false, 4};
    CHECK(play(rig.recover()) == BlockStatus::rendered);
    const auto r = rig.push({&bad, 1}, 4, out);
    CHECK(r.status == BlockStatus::held && r.filledFrames == 4 && r.clampedSamples == 4 && r.outputPeak == outputCeiling);
    CHECK(rig.left[0] == outputCeiling && rig.left[1] == 0 && rig.left[2] == -outputCeiling && rig.left[3] == 0);
    CHECK(rig.core.setMix(id, {0.5f, 0.0f, false}));
    CHECK(play() == BlockStatus::rendered && lose(fill, 4, out, 0.1f) == BlockStatus::held);
    // Beside a source that plays it is mixed in, not counted as ready.
    const float quiet[4]{};
    const auto other = rig.core.registerMono(1.0f);
    const SourceBlock two[]{{id, tail, 4, false, 4}, {other, quiet, 4, true}};
    CHECK(play() == BlockStatus::rendered);
    const auto beside = rig.push({two, 2}, 4);
    CHECK(beside.status == BlockStatus::rendered && beside.missingSources == 1 && beside.filledFrames == 0 && rig.left[3] == 0.1f);
}

void noAllocation() {
    Rig rig;
    float pcm[256]{0.25f};
    const SourceBlock source{rig.core.registerMono(0.5f), pcm, 256, true};
    const SourceBlockView view{&source, 1};
    const auto recovery = rig.recover();
    forbidHeap = true;
    const auto first = rig.push(view, 256, recovery);
    const auto applied = rig.core.setMix(source.source, {0.4f, -0.5f, false});
    const auto second = rig.push(view, 256);
    rig.core.stopOutput();
    const auto third = rig.push(view, 256);
    const auto malformed = rig.core.process({firstContext, 4, 768, 256}, view, {pcm, nullptr, 256});
    forbidHeap = false;
    CHECK(first.status == BlockStatus::rendered && applied && second.status == BlockStatus::rendered);
    CHECK(third.status == BlockStatus::locked && malformed.status == BlockStatus::invalidView);
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::string_view name{argv[1]};
    if (name == "mono_golden") monoGolden();
    else if (name == "stop") stop();
    else if (name == "isolated_tones") isolatedTones();
    else if (name == "formats") formats();
    else if (name == "aliases") aliases();
    else if (name == "missing_pcm") missingPcm();
    else if (name == "bounds") bounds();
    else if (name == "supply_hold") supplyHold();
    else if (name == "supply_fill") supplyFill();
    else if (name == "stereo") stereo();
    else if (name == "no_allocation") noAllocation();
    else return 2;
}
