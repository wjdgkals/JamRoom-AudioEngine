// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 4.5.5j CP4: a minimal VST3 test host for the JamRoom Bridge plugin
// binary. Not a DAW: it loads the .vst3 through JUCE's VST3 hosting, calls
// processBlock on its own thread at the real-time pace of the rate, and checks
// what a DAW user would hear. The JamRoom body runs as a separate process
// (`p2bridge ... mode=body`), so plugin and body really are two processes.
// Nothing is played: the host has no audio device.
//
//   bridgehost <path to JamRoom Bridge.vst3> <phase> [seconds] [block] [rate]
//     phase=locked    the body serves, output stays dry (locked) until Recover
//     phase=recover   presses Recover (as the plugin's button does), expects remote audio
//     phase=rate      96 kHz: the body refuses; output = input exactly
//     phase=nobody    no body: output = input exactly, nothing remote
//
// The test-only "press" of Recover writes the plugin's own request counter in
// the bridge's shared memory (what the plugin's Recover button does).
// Exit: 0 the phase's checks held, 3 a check failed, 2 setup error.
#include "bridge/HostBackend.hpp"  // preciseSleepUs (and PcmBridge)

#include <juce_audio_processors/juce_audio_processors.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>

namespace br = jamroom::bridge;

static float ident(br::U f) {  // the bench identification noise (any broadband signal works here)
    br::U x = 0x9E3779B97F4A7C15ull * (f + 1);
    x ^= x >> 31;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 29;
    return 0.1f * (float(double(x >> 11) * (2.0 / 9007199254740992.0)) - 1.0f);
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: bridgehost <JamRoom Bridge.vst3> locked|recover|rate|nobody [seconds] [block] [rate]\n");
        return 2;
    }
    const juce::String path = juce::CharPointer_UTF8(argv[1]);
    const std::string phase = argv[2];
    const double seconds = argc > 3 ? std::atof(argv[3]) : 6.0;
    const int block = argc > 4 ? std::atoi(argv[4]) : 256;
    const double rate = argc > 5 ? std::atof(argv[5]) : phase == "rate" ? 96000.0 : 48000.0;
    juce::ScopedJuceInitialiser_GUI juceInit;
    juce::VST3PluginFormat vst3;
    juce::OwnedArray<juce::PluginDescription> types;
    vst3.findAllTypesForFile(types, path);
    if (types.isEmpty()) { std::fprintf(stderr, "no plugin in the file\n"); return 2; }
    juce::String error;
    std::unique_ptr<juce::AudioPluginInstance> plugin = vst3.createInstanceFromDescription(*types[0], rate, block, error);
    if (!plugin) { std::fprintf(stderr, "load failed\n"); return 2; }
    std::printf("plugin name=%s latency=%d\n", plugin->getName().toRawUTF8(), plugin->getLatencySamples());
    plugin->setPlayConfigDetails(2, 2, rate, block);
    plugin->setNonRealtime(false);
    plugin->prepareToPlay(rate, block);

    // Observe the bridge (and "press" Recover) through the shared memory.
    br::SharedRegion map;
    const bool mapped = map.open(br::defaultName(), false);

    juce::AudioBuffer<float> buf(2, block);
    juce::MidiBuffer midi;
    const double periodUs = double(block) * 1e6 / rate;
    const br::U start = br::nowUs() + 2000;
    br::U calls = 0, f = 0, dryExact = 0, dryFrames = 0, remoteFrames = 0, lateCalls = 0;
    double remoteEnergy = 0, maxAbs = 0;
    bool pressed = false;
    br::U recoverAtCall = ~br::U(0);
    // 4.5.5j.1: absolute times (the system-wide monotonic clock the body's
    // `event` lines use): Recover pressed, first call with remote PCM.
    br::U pressUs = 0, firstRemoteUs = 0, firstRemoteCall = 0;
    while (true) {
        const br::U due = start + br::U(double(calls) * periodUs);
        while (br::nowUs() + 1000 < due) br::preciseSleepUs(300);
        while (br::nowUs() < due) {}
        if (br::nowUs() > due + br::U(periodUs / 2)) ++lateCalls;
        for (int i = 0; i < block; ++i) {
            const float x = ident(f + br::U(i));
            buf.setSample(0, i, x);
            buf.setSample(1, i, 0.5f * x);  // right at half level: tells the channels apart (an inverted
                                            // right would cancel in the engine's mono downmix (L+R)/2)
        }
        const br::U callUs = br::nowUs();
        plugin->processBlock(buf, midi);
        const br::U remoteBefore = remoteFrames;
        for (int i = 0; i < block; ++i) {
            const float x = ident(f + br::U(i));
            const float l = buf.getSample(0, i), r = buf.getSample(1, i);
            maxAbs = std::max(maxAbs, double(std::max(std::fabs(l), std::fabs(r))));
            const float dl = l - x, dr = r - 0.5f * x;  // what the plugin added to the dry input (monitor on)
            ++dryFrames;
            if (dl == 0.f && dr == 0.f) ++dryExact;
            else { ++remoteFrames; remoteEnergy += double(dl) * dl + double(dr) * dr; }
        }
        if (pressed && !firstRemoteUs && remoteFrames > remoteBefore) { firstRemoteUs = callUs; firstRemoteCall = calls; }
        f += br::U(block);
        ++calls;
        const double t = double(calls) * periodUs / 1e6;
        if (phase == "recover" && !pressed && t >= 2.0 && mapped) {
            pressed = true;
            recoverAtCall = calls;
            pressUs = br::nowUs();
            map.get()->recoverRequests.fetch_add(1);  // the plugin's Recover button
        }
        if (t >= seconds) break;
    }
    const auto* rg = mapped ? map.get() : nullptr;
    const bool served = rg && rg->hostState.load() == br::hRunning;
    std::printf("phase=%s rate=%.0f block=%d calls=%llu late_calls=%llu frames=%llu dry_exact=%llu remote_frames=%llu remote_rms=%.4f "
                "max_abs=%.4f body_served=%d body_refusal=%u body_latency=%u underruns=%llu\n",
                phase.c_str(), rate, block, (unsigned long long)calls, (unsigned long long)lateCalls, (unsigned long long)dryFrames,
                (unsigned long long)dryExact, (unsigned long long)remoteFrames,
                remoteFrames ? std::sqrt(remoteEnergy / double(2 * remoteFrames)) : 0.0, maxAbs, int(served),
                rg ? rg->hostRefusal.load() : 0u, rg ? rg->hostLatency.load() : 0u,
                (unsigned long long)(rg ? rg->downUnderrun.load() : 0));
    plugin->releaseResources();
    plugin.reset();
    bool ok = true;
    if (phase == "locked") ok = served && remoteFrames == 0;            // body serves, output locked: dry only
    else if (phase == "recover") ok = served && remoteFrames > dryFrames / 4 && maxAbs <= 0.5 + 0.11 &&
                                      rg && rg->recoverRequests.load() > 0;  // remote tone after Recover
    else if (phase == "rate") ok = remoteFrames == 0 && (!rg || rg->hostRefusal.load() == 2);  // refused: dry only
    else if (phase == "nobody") ok = remoteFrames == 0;
    if (phase == "recover")
        std::printf("recover press_abs_us=%llu first_remote_abs_us=%llu press_to_remote_ms=%.3f press_call=%llu first_remote_call=%llu\n",
                    (unsigned long long)pressUs, (unsigned long long)firstRemoteUs,
                    firstRemoteUs ? double(firstRemoteUs - pressUs) / 1e3 : -1.0, (unsigned long long)recoverAtCall,
                    (unsigned long long)firstRemoteCall);
    std::printf("verdict %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 3;
}
