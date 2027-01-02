// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Stage 4.4.1/4.4.2: thin JUCE glue for DeviceSession. WASAPI and the optional
// ASIO type come from the pinned SonoBus copy of JUCE 7. ASIO is compiled only
// with JUCE_ASIO=1 and an official SDK; otherwise makeAsio() is null.

#include "DeviceSession.hpp"

#include <juce_audio_devices/juce_audio_devices.h>
#ifdef _WIN32
#include <winsock2.h>  // before windows.h, for a program that includes the engine after this
#include <windows.h>
#endif

#include <chrono>
#include <memory>

namespace jamroom::audio::windows_lab {

enum class WasapiMode { shared, exclusive };

inline std::unique_ptr<juce::AudioIODeviceType> makeWasapi(WasapiMode mode) {
    return std::unique_ptr<juce::AudioIODeviceType>(juce::AudioIODeviceType::createAudioIODeviceType_WASAPI(
        mode == WasapiMode::exclusive ? juce::WASAPIDeviceMode::exclusive : juce::WASAPIDeviceMode::shared));
}

// Null without an official ASIO SDK build. Callers must not substitute another
// type. JUCE scans ASIO names from the registry only; createDevice() loads the
// vendor driver, so it happens only in open() after explicit selection.
inline std::unique_ptr<juce::AudioIODeviceType> makeAsio() {
    return std::unique_ptr<juce::AudioIODeviceType>(juce::AudioIODeviceType::createAudioIODeviceType_ASIO());
}

inline std::uint64_t steadyMicros(void*) noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Owner thread, as often as heartbeat(). JUCE hands over what a driver reports
// (ASIO: a changed buffer or sample rate; WASAPI: the device went away) as
// Windows messages of the thread that initialised JUCE. A program that runs no
// JUCE or Windows message loop on that thread must call this, or the session
// never hears of it: the output stays open on a device that has changed.
inline void pumpMessages() {
#ifdef _WIN32
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
#endif
}

// All methods except the AudioIODeviceCallback overrides run on the JUCE
// message thread, which is also the DeviceSession owner thread: the thread
// that made juce::ScopedJuceInitialiser_GUI (see pumpMessages()).
class JuceBackend final : public DeviceBackend,
                          private juce::AudioIODeviceCallback,
                          private juce::AudioIODeviceType::Listener {
public:
    explicit JuceBackend(std::unique_ptr<juce::AudioIODeviceType> type) : type_(std::move(type)) {
        if (type_) type_->addListener(this);
    }
    ~JuceBackend() override {
        stop();
        close();
        if (type_) type_->removeListener(this);
    }

    bool available() const noexcept { return type_ != nullptr; }

    std::vector<std::string> outputs() override { return names(false); }
    std::vector<std::string> inputs() override { return names(true); }  // names only: opens nothing

    bool open(const DeviceRequest& request, Negotiated& actual) override {
        close();
        if (!type_) return false;
        // Output only unless inputs are requested: an empty input name never
        // opens a capture endpoint. 4.5.4b: with inputs, the capture endpoint
        // (ASIO: the same driver) opens in the same device object, so input
        // and output share one callback, start, stop and lifetime.
        const juce::String inputName = request.inputs > 0 ? juce::String(request.input.empty() ? request.output : request.input)
                                                          : juce::String();
        device_.reset(type_->createDevice(juce::String(request.output), inputName));
        if (!device_) return false;
        selected_ = juce::String(request.output);
        selectedInput_ = inputName;
        juce::BigInteger outputs, inputs;
        if (request.firstOutput < 0 || request.firstInput < 0 || request.inputs < 0 || request.inputs > 2) return false;
        outputs.setRange(request.firstOutput, 2, true);  // 4.5.4a: the selected stereo pair only
        if (request.inputs > 0) inputs.setRange(request.firstInput, request.inputs, true);
        lastError_ = device_->open(inputs, outputs, double(request.rate), request.buffer);
        if (lastError_.isNotEmpty()) return false;
        const auto active = device_->getActiveOutputChannels();
        const auto activeIn = device_->getActiveInputChannels();
        actual.rate = device_->getCurrentSampleRate();
        actual.buffer = device_->getCurrentBufferSizeSamples();
        actual.outputs = active.countNumberOfSetBits();
        actual.exactOutputs = active == outputs;
        actual.inputsClosed = activeIn.isZero();
        actual.inputs = activeIn.countNumberOfSetBits();
        actual.exactInputs = activeIn == inputs;
        return true;
    }

    bool start(DeviceSink& sink) override {
        if (!device_) return false;
        sink_ = &sink;
        device_->start(this);  // Calls audioDeviceAboutToStart on this thread.
        return device_->isPlaying();
    }

    void stop() override {
        if (device_) device_->stop();  // JUCE joins the callback via its start/stop lock.
    }

    void close() override {
        if (device_) device_->close();
        device_.reset();
        sink_ = nullptr;
        selected_ = {};
        selectedInput_ = {};
    }

    juce::String lastError() const { return lastError_; }
    // 4.5.5i, owner thread, after open(): what the driver reports (frames;
    // -1 when no device is open). ASIO drivers include their buffer and any
    // safety offset in these figures (ASIOGetLatencies).
    int inputLatency() const { return device_ ? device_->getInputLatencyInSamples() : -1; }
    int outputLatency() const { return device_ ? device_->getOutputLatencyInSamples() : -1; }
    int bitDepth() const { return device_ ? device_->getCurrentBitDepth() : -1; }

    // 4.5.4a, owner thread, after open(): what the opened device offers
    // (console only: channel and device names are never logged).
    template <class Emit>
    void details(Emit&& emit) const {
        if (!device_) return;
        const auto names = device_->getOutputChannelNames();
        for (int i = 0; i < names.size(); ++i) emit("output_channel", juce::String(i) + ": " + names[i]);
        const auto inNames = device_->getInputChannelNames();
        for (int i = 0; i < inNames.size(); ++i) emit("input_channel", juce::String(i) + ": " + inNames[i]);
        emit("input_latency_frames", juce::String(device_->getInputLatencyInSamples()));
        for (const auto b : device_->getAvailableBufferSizes()) emit("buffer_size", juce::String(b));
        for (const auto r : device_->getAvailableSampleRates()) emit("sample_rate", juce::String(r));
        emit("output_latency_frames", juce::String(device_->getOutputLatencyInSamples()));
        emit("bit_depth", juce::String(device_->getCurrentBitDepth()));
    }

private:
    std::vector<std::string> names(bool input) {
        std::vector<std::string> names;
        if (!type_) return names;
        type_->scanForDevices();
        for (const auto& name : type_->getDeviceNames(input)) names.push_back(name.toStdString());
        return names;
    }
    void audioDeviceAboutToStart(juce::AudioIODevice* device) override {
        if (sink_) sink_->started(device->getCurrentSampleRate(), device->getCurrentBufferSizeSamples());
    }
    void audioDeviceIOCallbackWithContext(const float* const* ins, int inChannels, float* const* outs, int channels,
                                          int frames, const juce::AudioIODeviceCallbackContext&) override {
        // 4.5.4b: JUCE passes only the active input channels, in order.
        if (sink_ && ins && inChannels > 0) sink_->capture(ins, inChannels, frames);
        if (sink_) sink_->render(outs, channels, frames);
        else for (int c = 0; c < channels; ++c) if (outs[c]) juce::FloatVectorOperations::clear(outs[c], frames);
    }
    // JUCE WASAPI reports invalidation and its own sample-rate reopen through
    // stop(); JUCE ASIO's reset request (buffer/rate change, resync) does
    // close() -> stop() -> open() -> start(), so both arrive as stopped first.
    void audioDeviceStopped() override { if (sink_) sink_->fault(DeviceFault::stopped); }
    void audioDeviceError(const juce::String&) override { if (sink_) sink_->fault(DeviceFault::error); }
    void audioDeviceListChanged() override {
        if (!sink_ || selected_.isEmpty()) return;
        if (!type_->getDeviceNames(false).contains(selected_)) sink_->fault(DeviceFault::disconnected);
        else if (selectedInput_.isNotEmpty() && type_->hasSeparateInputsAndOutputs() &&
                 !type_->getDeviceNames(true).contains(selectedInput_))
            sink_->fault(DeviceFault::disconnected);  // 4.5.4b: the capture endpoint went away
    }

    std::unique_ptr<juce::AudioIODeviceType> type_;
    std::unique_ptr<juce::AudioIODevice> device_;
    DeviceSink* sink_{};
    juce::String selected_, selectedInput_, lastError_;
};

} // namespace jamroom::audio::windows_lab
