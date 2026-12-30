// SPDX-License-Identifier: GPL-3.0-or-later
// BL-023: the steps of docs/INTEGRATION.md in a program outside this project.
// Virtual device, no sound, no Recover: what it builds and links with counts.
// On Windows also the real device's adapter: names only, nothing is opened.
#ifdef CONSUMER_REAL_DEVICE
#include "JuceWasapi.hpp"
#endif
#include "EngineHost.hpp"
#include "P2Engine.hpp"
#include "SimDevice.hpp"

#include <chrono>
#include <cstdio>
#include <thread>

using namespace jamroom::audio;
using namespace jamroom::audio::p2;

int main() {
    const EngineHost host;
    if (!host.ok()) { std::puts("FAIL host"); return 1; }
#ifdef CONSUMER_REAL_DEVICE
    const juce::ScopedJuceInitialiser_GUI messages;
    windows_lab::JuceBackend real(windows_lab::makeWasapi(windows_lab::WasapiMode::exclusive));
    if (!real.available()) { std::puts("FAIL wasapi"); return 1; }
    std::printf("outputs=%zu\n", real.outputs().size());
#if JUCE_ASIO
    if (!windows_lab::JuceBackend(windows_lab::makeAsio()).available()) { std::puts("FAIL asio"); return 1; }
#endif
    windows_lab::pumpMessages();
#endif
    windows_lab::engine::SimDevice device({256});
    P2Engine engine(device, P2Config{}, {nullptr, steadyUs}, EngineHost::sleeper());
    engine.setThreadInit(EngineHost::threadInit);
    if (!engine.portsOpen()) { std::puts("FAIL ports"); return 1; }
    if (engine.open({"virtual", 48000, 0, 0, 1, 0, ""}) != OpenError::none) { std::puts("FAIL open"); return 1; }
    engine.start();
    for (int i = 0; i < 10; ++i) {
        engine.heartbeat();
        engine.service();
        engine.reap();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const bool locked = !engine.session().outputOpen();
    engine.emergencyStop();
    engine.close();
    std::puts(locked ? "OK" : "FAIL open without Recover");
    return locked ? 0 : 1;
}
