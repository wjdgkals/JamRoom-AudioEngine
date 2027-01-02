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
#include <type_traits>
#include <utility>

using namespace jamroom::audio;
using namespace jamroom::audio::p2;

// BL-059: an app cannot turn the send on, open, stop or recover past the engine.
// Each of these compiled before, and then a Stop or revoke() could be undone.
template <class T, class = void> struct CanEnable : std::false_type {};
template <class T> struct CanEnable<T, std::void_t<decltype(std::declval<T&>().enable())>> : std::true_type {};
template <class T, class = void> struct CanOpenInput : std::false_type {};
template <class T> struct CanOpenInput<T, std::void_t<decltype(std::declval<T&>().setInputOpen(true))>> : std::true_type {};
template <class T, class = void> struct CanRenew : std::false_type {};
template <class T> struct CanRenew<T, std::void_t<decltype(std::declval<T&>().setLeaseLimit(0))>> : std::true_type {};
using Input = std::remove_reference_t<decltype(std::declval<P2Engine&>().input())>;
static_assert(!CanEnable<Input>::value && !CanOpenInput<Input>::value && !CanRenew<Input>::value, "input() gives the send away");
static_assert(CanEnable<windows_lab::InputPath>::value && CanOpenInput<windows_lab::InputPath>::value && CanRenew<windows_lab::InputPath>::value, "the check itself");
static_assert(std::is_const_v<std::remove_reference_t<decltype(std::declval<P2Engine&>().session())>>, "session() gives the device away");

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
    (void)engine.input().setGain(1.f);  // what an app may do with its input
    engine.input().setMute(false);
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
