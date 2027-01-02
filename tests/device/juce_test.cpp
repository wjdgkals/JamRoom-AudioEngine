// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 4.4.1 JUCE glue without hardware. "glue" drives JuceBackend through a
// fake juce::AudioIODeviceType. "wasapi_list" only scans WASAPI endpoint names;
// it never creates, opens or starts a device. "messages": what a driver tells
// JUCE reaches the session only through the owner's pumpMessages().
#include "JuceWasapi.hpp"
#ifdef _WIN32
#include "ConsoleText.hpp"
#endif

#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>

using namespace jamroom::audio;
using namespace jamroom::audio::windows_lab;

namespace {
#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #x); std::abort(); } } while (false)

struct Script {
    juce::StringArray names{"Speakers", "Interface II"}, ins{"Microphone", "Interface II"};
    double defaultRate{48000}, forceRate{};
    int defaultBuffer{128}, forceBuffer{}, channels{2};
    bool separate{true};
    juce::String openError, inputName{"unset"};
    juce::BigInteger requestedIns, requestedOuts;
    int creates{}, opens{}, closes{};
    struct Fake* device{};
};

struct Fake final : juce::AudioIODevice {
    Fake(const juce::String& name, Script& s) : AudioIODevice(name, "Fake"), script(s) { s.device = this; }
    ~Fake() override { close(); if (script.device == this) script.device = nullptr; }
    juce::StringArray getOutputChannelNames() override { return {"L", "R"}; }
    juce::StringArray getInputChannelNames() override { return {"In"}; }
    juce::Array<double> getAvailableSampleRates() override { return {44100, 48000}; }
    juce::Array<int> getAvailableBufferSizes() override { return {128, 256}; }
    int getDefaultBufferSize() override { return script.defaultBuffer; }
    juce::String open(const juce::BigInteger& ins, const juce::BigInteger& outs, double rate, int buffer) override {
        ++script.opens;
        script.requestedIns = ins;
        script.requestedOuts = outs;
        if (script.openError.isNotEmpty()) return script.openError;
        sampleRate = script.forceRate ? script.forceRate : (rate > 0 ? rate : script.defaultRate);
        bufferSize = script.forceBuffer ? script.forceBuffer : (buffer > 0 ? buffer : script.defaultBuffer);
        activeOuts = outs;
        if (script.channels < 2) activeOuts.setBit(1, false);
        activeIns = ins;
        isOpen_ = true;
        return {};
    }
    void close() override {
        if (!isOpen_) return;
        stop();
        isOpen_ = false;
        ++script.closes;
    }
    bool isOpen() override { return isOpen_; }
    // Same order as the JUCE WASAPI device: aboutToStart before callbacks,
    // audioDeviceStopped from stop().
    void start(juce::AudioIODeviceCallback* cb) override {
        if (!isOpen_ || !cb || started) return;
        cb->audioDeviceAboutToStart(this);
        callback = cb;
        started = true;
    }
    void stop() override {
        if (!started) return;
        started = false;
        auto* local = std::exchange(callback, nullptr);
        if (local) local->audioDeviceStopped();
    }
    bool isPlaying() override { return started && isOpen_; }
    juce::String getLastError() override { return {}; }
    int getCurrentBufferSizeSamples() override { return bufferSize; }
    double getCurrentSampleRate() override { return sampleRate; }
    int getCurrentBitDepth() override { return 32; }
    juce::BigInteger getActiveOutputChannels() const override { return activeOuts; }
    juce::BigInteger getActiveInputChannels() const override { return activeIns; }
    int getOutputLatencyInSamples() override { return 0; }
    int getInputLatencyInSamples() override { return 0; }

    // Driver thread stand-in: buffers prefilled with a sentinel.
    std::array<float, 1024> left{}, right{};
    bool pump(int n) {
        left.fill(7); right.fill(-7);
        if (!started) return false;
        float* outs[]{left.data(), right.data()};
        callback->audioDeviceIOCallbackWithContext(nullptr, 0, outs, activeOuts.countNumberOfSetBits(), n, {});
        return true;
    }
    bool silent(int n) const {
        for (int i = 0; i < n; ++i) if (left[i] != 0 || right[i] != 0) return false;
        return true;
    }
    void fail() { if (callback) callback->audioDeviceError("injected"); }

    Script& script;
    juce::AudioIODeviceCallback* callback{};
    juce::BigInteger activeOuts, activeIns;
    double sampleRate{};
    int bufferSize{};
    bool isOpen_{}, started{};
};

struct FakeType final : juce::AudioIODeviceType {
    explicit FakeType(Script& s) : AudioIODeviceType("Fake"), script(s) {}
    void scanForDevices() override {}
    juce::StringArray getDeviceNames(bool input) const override { return input ? script.ins : script.names; }
    int getDefaultDeviceIndex(bool) const override { return 0; }
    int getIndexOfDevice(juce::AudioIODevice* d, bool) const override { return d ? script.names.indexOf(d->getName()) : -1; }
    bool hasSeparateInputsAndOutputs() const override { return script.separate; }
    juce::AudioIODevice* createDevice(const juce::String& out, const juce::String& in) override {
        ++script.creates;
        script.inputName = in;
        return script.names.contains(out) ? new Fake(out, script) : nullptr;
    }
    void changed() { callDeviceChangeListeners(); }
    Script& script;
};

struct Rig {
    std::uint64_t us{100}, id{};
    static std::uint64_t now(void* p) noexcept { return *static_cast<std::uint64_t*>(p); }
    static void feed(void*, Packet& p, std::size_t n) noexcept {
        for (std::size_t i = 0; i < n; ++i) { p.planes[0][i] = .125f; p.planes[1][i] = .25f; }
        p.ready[0] = p.ready[1] = true;
    }
    Script script;
    FakeType* type{new FakeType(script)};
    JuceBackend backend{std::unique_ptr<juce::AudioIODeviceType>(type)};
    DeviceSession session{backend, {&us, now}, {nullptr, feed}};

    Fake& device() { REQUIRE(script.device); return *script.device; }
    void recover() {
        Command c{session.authority(), ++id, CommandKind::recover};
        c.explicitRecovery = true;
        c.safetyRevision = session.revision();
        REQUIRE(session.submit(c).outcome == Outcome::accepted);
        REQUIRE(device().pump(128));
        Result r;
        REQUIRE(session.poll(r) && r.outcome == Outcome::applied);
        REQUIRE(device().left[127] == .375f && device().right[127] == .375f);
    }
};

void glue() {
    {
        Rig rig;
        REQUIRE((rig.session.list() == std::vector<std::string>{"Speakers", "Interface II"}));
        REQUIRE((rig.session.listInputs() == std::vector<std::string>{"Microphone", "Interface II"}) && rig.script.creates == 0);
        REQUIRE(rig.session.open({"Missing", 48000, 128}) == OpenError::notListed && rig.script.creates == 0);
        REQUIRE(rig.session.open({"Interface II", 48000, 128}) == OpenError::none);
        // Output channels 0-1 only, no input endpoint or channel.
        REQUIRE(rig.script.inputName.isEmpty() && rig.script.requestedIns.isZero());
        REQUIRE(rig.script.requestedOuts.countNumberOfSetBits() == 2 && rig.script.requestedOuts[0] && rig.script.requestedOuts[1]);
        for (int k = 0; k < 3; ++k) { REQUIRE(rig.device().pump(128)); REQUIRE(rig.device().silent(128)); }
        rig.recover();
        REQUIRE(rig.session.stop(rig.session.authority()));
        REQUIRE(rig.device().pump(128) && rig.device().silent(128));
        rig.session.close();  // Intentional stop is not a fault.
        REQUIRE(rig.script.closes == 1 && !rig.script.device && rig.session.fault() == DeviceFault::none);

        REQUIRE(rig.session.open({"Interface II", 48000, 128}) == OpenError::none);
        rig.recover();
        rig.device().fail();
        REQUIRE(rig.session.fault() == DeviceFault::error);
        REQUIRE(rig.device().pump(128) && rig.device().silent(128));
        REQUIRE(rig.session.service() == DeviceState::faulted && !rig.script.device && rig.script.closes == 2);
        REQUIRE(rig.session.restart() == OpenError::none);
        REQUIRE(rig.device().pump(128) && rig.device().silent(128));  // New generation starts locked.
        rig.recover();

        // JUCE WASAPI's own sample-rate reopen: stop() then start() on the same device.
        auto* cb = rig.device().callback;
        rig.device().stop();
        rig.device().start(cb);
        REQUIRE(rig.session.fault() == DeviceFault::stopped);
        REQUIRE(rig.device().pump(128) && rig.device().silent(128));
        REQUIRE(rig.session.service() == DeviceState::faulted);

        // Endpoint removal reported through the device list.
        REQUIRE(rig.session.restart() == OpenError::none);
        rig.recover();
        rig.script.names.removeString("Interface II");
        rig.type->changed();
        REQUIRE(rig.session.fault() == DeviceFault::disconnected);
        REQUIRE(rig.device().pump(128) && rig.device().silent(128));
        REQUIRE(rig.session.service() == DeviceState::faulted);
        REQUIRE(rig.session.restart() == OpenError::notListed && rig.session.state() == DeviceState::closed);
    }
    {
        Rig rig;  // JUCE ASIO reset request: close() -> open() -> start() on the same device.
        rig.script.separate = false;
        REQUIRE(rig.session.open({"Interface II", 48000, 128}) == OpenError::none);
        REQUIRE(rig.script.inputName.isEmpty() && rig.script.requestedIns.isZero());
        rig.recover();
        auto& d = rig.device();
        auto* cb = d.callback;
        d.close();
        REQUIRE(d.open({}, rig.script.requestedOuts, 48000, 256).isEmpty());  // Driver changed its size.
        d.start(cb);
        REQUIRE(rig.session.fault() == DeviceFault::stopped);
        REQUIRE(d.pump(256) && d.silent(256));  // JUCE restarted, the session stays silent.
        REQUIRE(rig.session.service() == DeviceState::faulted && !rig.script.device);
        REQUIRE(rig.session.restart() == OpenError::none);
        REQUIRE(rig.device().pump(128) && rig.device().silent(128));
        rig.recover();
    }
    {
        Rig rig;  // Driver changes the buffer: refused and closed before start.
        rig.script.forceBuffer = 144;
        REQUIRE(rig.session.open({"Interface II", 48000, 128}) == OpenError::format);
        REQUIRE(rig.session.formatCheck() == FormatCheck::bufferMismatch && rig.script.closes == 1 && !rig.script.device);
        rig.script.forceBuffer = 0;
        rig.script.channels = 1;
        REQUIRE(rig.session.open({"Interface II", 48000, 128}) == OpenError::format);
        REQUIRE(rig.session.formatCheck() == FormatCheck::channels);
        rig.script.channels = 2;
        rig.script.openError = "busy";
        REQUIRE(rig.session.open({"Interface II", 48000, 128}) == OpenError::backend);
        REQUIRE(rig.backend.lastError() == "busy" && !rig.script.device);
        rig.script.openError = {};
        REQUIRE(rig.session.open({"Interface II", 0, 0}) == OpenError::none);
        REQUIRE(rig.session.negotiated().rate == 48000 && rig.session.negotiated().buffer == 128);
    }
    std::printf("juce_glue=ok wasapi_shared_order=aboutToStart,callback,stopped\n");
}

// As juce_ASIO_windows.cpp: the driver asks for a reset on a thread of its own
// (a changed buffer or rate), a timer of JUCE then reopens the device.
struct AsioReset final : juce::Timer {
    explicit AsioReset(Fake& f) : device(f) {}
    ~AsioReset() override { stopTimer(); }
    void timerCallback() override {
        stopTimer();
        auto* cb = device.callback;
        const auto outs = device.activeOuts;
        device.close();
        device.open({}, outs, 48000, 256);
        if (cb) device.start(cb);
    }
    Fake& device;
};
// As juce_WASAPI_windows.cpp: the device's thread ends and says so.
struct WasapiEnd final : juce::AsyncUpdater {
    explicit WasapiEnd(Fake& f) : device(f) {}
    ~WasapiEnd() override { cancelPendingUpdate(); }
    void handleAsyncUpdate() override { device.stop(); }
    Fake& device;
};

template <class Event, class Raise>
void message(const char* name, Raise&& raise) {
    Rig rig;
    REQUIRE(rig.session.open({"Interface II", 48000, 128}) == OpenError::none);
    rig.recover();
    {
        Event event(rig.device());
        std::thread([&] { raise(event); }).join();
        // An owner that only sleeps between its calls is never told.
        for (int i = 0; i < 100; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        REQUIRE(rig.session.fault() == DeviceFault::none && rig.session.service() == DeviceState::open);
        for (int i = 0; i < 5000 && rig.session.fault() == DeviceFault::none; ++i) {
            pumpMessages();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        REQUIRE(rig.session.fault() == DeviceFault::stopped);
    }
    REQUIRE(rig.session.service() == DeviceState::faulted && !rig.script.device);  // locked until a new open and Recover
    REQUIRE(rig.session.restart() == OpenError::none);
    REQUIRE(rig.device().pump(128) && rig.device().silent(128));
    rig.recover();
    std::printf("juce_messages %s=ok\n", name);
}

int messages() {
    message<AsioReset>("asio_reset", [](AsioReset& e) { e.startTimer(20); });
    message<WasapiEnd>("wasapi_end", [](WasapiEnd& e) { e.triggerAsyncUpdate(); });
    return 0;
}

#ifdef _WIN32
// A device with a Korean name, typed on the command line: this program again,
// started as a console starts one. "names" is the parent, "name" the child.
int names() {
    wchar_t self[MAX_PATH]{};
    REQUIRE(GetModuleFileNameW(nullptr, self, MAX_PATH) > 0);
    std::wstring line = L"\"" + std::wstring(self) + L"\" name device=\"\uC2A4\uD53C\uCEE4(USB 2.0)\"";
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    REQUIRE(CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi));
    DWORD rc = 1;
    REQUIRE(WaitForSingleObject(pi.hProcess, 60000) == WAIT_OBJECT_0 && GetExitCodeProcess(pi.hProcess, &rc));
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    REQUIRE(rc == 0);
    std::printf("juce_names=ok\n");
    return 0;
}
int name(int argc, char** argv) {
    using namespace jamroom::audio::p2;
    const auto value = [](const std::string& a) { return a.substr(a.find('=') + 1); };
    Rig rig;
    rig.script.names.add(juce::String(L"\uC2A4\uD53C\uCEE4(USB 2.0)"));
    const auto typed = value(utf8Argument(2, argc, argv[2]));
    REQUIRE(rig.session.list().back() == typed);
    // Without it: the name in the code page is no device of the list.
    if (GetACP() != CP_UTF8) REQUIRE(rig.session.open({value(argv[2]), 48000, 128}) == OpenError::notListed);
    REQUIRE(rig.session.open({typed, 48000, 128}) == OpenError::none);
    const UINT before = GetConsoleOutputCP();
    {
        const Utf8Console text;
        REQUIRE(GetConsoleOutputCP() == (before ? UINT(CP_UTF8) : 0));
    }
    REQUIRE(GetConsoleOutputCP() == before);
    std::printf("juce_names acp=%u console=%u\n", GetACP(), before);
    return 0;
}
#endif

// Optional ASIO: with an SDK build, scan registry names only and never create
// a device (that would load a vendor driver). Without it, the type is absent
// and an ASIO request fails without falling back to WASAPI or anything else.
int asio() {
    JuceBackend backend(makeAsio());
#if JUCE_ASIO
    REQUIRE(backend.available());
    std::printf("asio=built outputs=%zu\n", backend.outputs().size());
#else
    REQUIRE(!backend.available());
    std::uint64_t us = 1;
    DeviceSession session{backend, {&us, Rig::now}};
    REQUIRE(session.list().empty());
    REQUIRE(session.open({"Interface II ASIO", 48000, 128}) == OpenError::notListed);
    REQUIRE(session.state() == DeviceState::closed);
    std::printf("asio=unavailable (built without SDK) fallback=none\n");
#endif
    return 0;
}

int wasapiList() {
    // Enumeration only: names come from the endpoint property store.
    int types = 0;
    for (auto mode : {WasapiMode::shared, WasapiMode::exclusive}) {
        JuceBackend backend(makeWasapi(mode));
        if (!backend.available()) continue;
        ++types;
        std::printf("wasapi_%s outputs=%zu\n", mode == WasapiMode::shared ? "shared" : "exclusive",
                    backend.outputs().size());
    }
#if JUCE_WINDOWS
    REQUIRE(types == 2);
#else
    std::printf("wasapi unavailable on this platform\n");
#endif
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    juce::ScopedJuceInitialiser_GUI init;
#ifdef _WIN32
    if (argc == 3 && std::string_view(argv[1]) == "name") return name(argc, argv);
#endif
    if (argc != 2) return 2;
    const std::string_view test(argv[1]);
    if (test == "glue") glue();
    else if (test == "wasapi_list") return wasapiList();
    else if (test == "messages") return messages();
    else if (test == "asio") return asio();
#ifdef _WIN32
    else if (test == "names") return names();
#endif
    else return 2;
    return 0;
}
