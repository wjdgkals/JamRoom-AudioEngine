// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 4.5.5j CP4: "JamRoom Bridge", a minimal VST3 plugin. The DAW owns the
// audio device; this plugin hands the track's PCM to the JamRoom body (a
// separate process that owns the P2 engine and the network) and mixes the
// remote PCM the body returns into the track output. It has no network code
// and opens no audio device (docs/VST3_BRIDGE_IO.md).
//
// Audio thread: BridgeClient::process only (shared memory, no allocation,
// lock, wait, I/O or socket). prepareToPlay/releaseResources: activate and
// deactivate (new session epoch each time). The editor reads status atomics
// on a 10 Hz timer.
//
// Latency report: 0 samples. The returned PCM is other musicians' audio, not
// a processed version of this track; delay compensation would delay the
// whole track (and with it the local monitor) without aligning anything
// (docs/VST3_BRIDGE_IO.md 6).
#include "bridge/PcmBridge.hpp"

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include <memory>

namespace {

namespace br = jamroom::bridge;

class BridgeProcessor final : public juce::AudioProcessor {
public:
    BridgeProcessor()
        : AudioProcessor(BusesProperties()
                             .withInput("Input", juce::AudioChannelSet::stereo(), true)
                             .withOutput("Output", juce::AudioChannelSet::stereo(), true)) {
        mapped_ = map_.open(br::defaultName());
        juce::Random rng;
        const auto token = (br::U(std::uint32_t(rng.nextInt())) << 32) ^ br::U(std::uint32_t(rng.nextInt())) ^ br::U(reinterpret_cast<std::uintptr_t>(this));
        if (mapped_) client_ = std::make_unique<br::BridgeClient>(map_.get(), token);
        if (client_) client_->setWakeHandle(map_.wakeHandle());  // 4.5.5j.1: signalled only while a body waits
        setLatencySamples(0);
    }
    ~BridgeProcessor() override { if (client_) client_->deactivate(); }

    // ---- lifecycle (non-real-time threads)
    void prepareToPlay(double sampleRate, int maximumExpectedSamplesPerBlock) override {
        if (!client_) return;
        client_->setSend(send_.load());
        client_->setReceive(receive_.load());
        client_->setMonitorInput(monitor_.load());
        client_->activate(sampleRate, maximumExpectedSamplesPerBlock, std::max(1, getTotalNumInputChannels()), !isNonRealtime());
    }
    void releaseResources() override {
        if (client_) client_->deactivate();
    }
    void setNonRealtime(bool isNonRealtime) noexcept override {
        AudioProcessor::setNonRealtime(isNonRealtime);
        if (client_) client_->setRealtime(!isNonRealtime);
    }

    bool isBusesLayoutSupported(const BusesLayout& layouts) const override {
        const auto in = layouts.getMainInputChannelSet(), out = layouts.getMainOutputChannelSet();
        const auto ok = [](const juce::AudioChannelSet& s) { return s == juce::AudioChannelSet::mono() || s == juce::AudioChannelSet::stereo(); };
        return ok(out) && (ok(in) || in.isDisabled());
    }

    // ---- audio thread
    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override { run(buffer, false); }
    void processBlockBypassed(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override { run(buffer, true); }

    // ---- editor-facing state (message thread)
    br::BridgeClient* client() noexcept { return client_.get(); }
    const br::Region* region() const noexcept { return mapped_ ? map_.get() : nullptr; }
    bool mapped() const noexcept { return mapped_; }
    bool send() const noexcept { return send_.load(); }
    bool receive() const noexcept { return receive_.load(); }
    bool monitor() const noexcept { return monitor_.load(); }
    void setSend(bool on) { send_.store(on); if (client_) client_->setSend(on); }
    void setReceive(bool on) { receive_.store(on); if (client_) client_->setReceive(on); }
    void setMonitor(bool on) { monitor_.store(on); if (client_) client_->setMonitorInput(on); }

    // ---- plumbing
    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "JamRoom Bridge"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}

    // Saved with the project: the three switches only (never Stop/Recover state).
    void getStateInformation(juce::MemoryBlock& dest) override {
        juce::XmlElement xml("JamRoomBridge");
        xml.setAttribute("send", send_.load());
        xml.setAttribute("receive", receive_.load());
        xml.setAttribute("monitor", monitor_.load());
        copyXmlToBinary(xml, dest);
    }
    void setStateInformation(const void* data, int size) override {
        if (auto xml = getXmlFromBinary(data, size); xml && xml->hasTagName("JamRoomBridge")) {
            setSend(xml->getBoolAttribute("send", true));
            setReceive(xml->getBoolAttribute("receive", true));
            setMonitor(xml->getBoolAttribute("monitor", true));
        }
    }

private:
    void run(juce::AudioBuffer<float>& buffer, bool bypassed) noexcept {
        juce::ScopedNoDenormals noDenormals;
        const int n = buffer.getNumSamples();
        const int inCh = std::min(getTotalNumInputChannels(), 2), outCh = std::min(getTotalNumOutputChannels(), 2);
        if (!client_) return;  // no shared memory: the buffer passes unchanged
        client_->setBypassed(bypassed);
        const float* ins[2]{};
        float* outs[2]{};
        for (int c = 0; c < inCh; ++c) ins[c] = buffer.getReadPointer(c);
        for (int c = 0; c < outCh; ++c) outs[c] = buffer.getWritePointer(c);
        client_->process(inCh > 0 ? ins : nullptr, inCh, outs, outCh, n);
        for (int c = outCh; c < buffer.getNumChannels(); ++c) buffer.clear(c, 0, n);
    }

    br::SharedRegion map_;
    bool mapped_{};
    std::unique_ptr<br::BridgeClient> client_;
    std::atomic<bool> send_{true}, receive_{true}, monitor_{true};

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(BridgeProcessor)
};

class BridgeEditor final : public juce::AudioProcessorEditor, private juce::Timer {
public:
    explicit BridgeEditor(BridgeProcessor& p) : AudioProcessorEditor(p), proc_(p) {
        title_.setText("JamRoom Bridge", juce::dontSendNotification);
        title_.setFont(juce::Font(18.0f, juce::Font::bold));
        status_.setJustificationType(juce::Justification::topLeft);
        detail_.setJustificationType(juce::Justification::topLeft);
        detail_.setFont(juce::Font(12.0f));
        for (auto* c : {&title_, &status_, &detail_}) addAndMakeVisible(*c);
        setup(send_, "Send to JamRoom", p.send(), [this] { proc_.setSend(send_.getToggleState()); });
        setup(receive_, "Receive remote audio", p.receive(), [this] { proc_.setReceive(receive_.getToggleState()); });
        setup(monitor_, "Monitor input (dry)", p.monitor(), [this] { proc_.setMonitor(monitor_.getToggleState()); });
        stop_.setButtonText("Stop");
        stop_.onClick = [this] { if (auto* c = proc_.client()) c->requestStop(); };
        recover_.setButtonText("Recover");
        recover_.onClick = [this] { if (auto* c = proc_.client()) c->requestRecover(); };
        addAndMakeVisible(stop_);
        addAndMakeVisible(recover_);
        setSize(380, 260);
        startTimerHz(10);
        timerCallback();
    }

    void paint(juce::Graphics& g) override { g.fillAll(getLookAndFeel().findColour(juce::ResizableWindow::backgroundColourId)); }
    void resized() override {
        auto r = getLocalBounds().reduced(12);
        title_.setBounds(r.removeFromTop(26));
        status_.setBounds(r.removeFromTop(40));
        detail_.setBounds(r.removeFromTop(48));
        for (auto* t : {&send_, &receive_, &monitor_}) t->setBounds(r.removeFromTop(24));
        r.removeFromTop(8);
        auto row = r.removeFromTop(28);
        stop_.setBounds(row.removeFromLeft(100));
        row.removeFromLeft(10);
        recover_.setBounds(row.removeFromLeft(100));
    }

private:
    void setup(juce::ToggleButton& b, const char* text, bool on, std::function<void()> f) {
        b.setButtonText(text);
        b.setToggleState(on, juce::dontSendNotification);
        b.onClick = std::move(f);
        addAndMakeVisible(b);
    }

    void timerCallback() override {
        auto* c = proc_.client();
        if (!proc_.mapped() || !c) {
            status_.setText("Not available: shared memory could not be opened.", juce::dontSendNotification);
            return;
        }
        const auto s = c->status();
        juce::String st;
        if (!s.owner) st = "Busy: another JamRoom Bridge instance is connected. This one passes audio through.";
        else if (s.offline) st = "Offline render: audio passes through; nothing is sent.";
        else if (s.localStop) st = "Stopped: remote audio muted. Press Recover to resume.";
        else if (!s.hostAlive && s.hostRefusal == 2)
            st = "Not connected: JamRoom needs 48 or 44.1 kHz (this project: " + juce::String(s.hostRefusedRate) + " Hz).";
        else if (!s.hostAlive && s.hostRefusal == 3) st = "Not connected: the DAW block size is too large. Choose a smaller one.";
        else if (!s.hostAlive) st = "Waiting for JamRoom (start the JamRoom body).";
        else if (!s.serving) st = "JamRoom is reconnecting...";
        else if (!s.outputOn) st = "Connected. JamRoom output is locked: press Recover to start.";
        else st = "Connected. Sending and receiving.";
        status_.setText(st, juce::dontSendNotification);
        juce::String d;
        if (s.serving)
            d << "Bridge latency: " << int(s.latencyFrames) << " samples (one DAW block)\n";
        d << "Underruns: " << juce::String((juce::int64)s.underruns) << "   Dropped blocks: " << juce::String((juce::int64)s.overflows);
        detail_.setText(d, juce::dontSendNotification);
    }

    BridgeProcessor& proc_;
    juce::Label title_, status_, detail_;
    juce::ToggleButton send_, receive_, monitor_;
    juce::TextButton stop_, recover_;
};

juce::AudioProcessorEditor* BridgeProcessor::createEditor() { return new BridgeEditor(*this); }

}  // namespace

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new BridgeProcessor(); }
