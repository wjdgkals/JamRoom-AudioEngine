// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 4.5.5h research: one AOO participant (one source to every peer, one
// sink per peer so each peer's PCM stays separate, as P2Engine's slots),
// behind one interface with two build-selected implementations:
//
//   JAE_AOO_OFFICIAL_IMPL=0  the pinned SonoBus AOO (cmake/AooPatch.cmake),
//                            the one P2Engine uses
//   JAE_AOO_OFFICIAL_IMPL=1  official AOO v2.0-pre4 (cmake/AooOfficial.cmake)
//
// The two libraries share namespace aoo and oscpack symbols, so one binary
// links exactly one of them. The transport is the caller's: send() hands
// every outgoing packet to Net::post(from, to, bytes), deliver() takes one.
// Peers are addressed by index; the official library gets a sockaddr_in per
// peer (127.0.0.1, port 20000 + index) that only names the peer and is never
// opened. Nothing here touches a socket or a clock: time is the caller's.
#pragma once

#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#endif

#if JAE_AOO_OFFICIAL_IMPL
#include "aoo.h"
#include "aoo_sink.h"
#include "aoo_source.h"
#include "codec/aoo_pcm.h"
#else
#include <aoo/aoo.h>
#include <aoo/aoo_pcm.h>
#endif

namespace aoobench {

struct Net {
    virtual void post(int from, int to, const uint8_t* data, int size) = 0;
    virtual ~Net() = default;
};

struct PeerConfig {
    int sampleRate = 48000;
    int maxBlock = 128;      // device callback frames (largest, when variable)
    bool fixedBlock = true;  // every process call has maxBlock frames
    int netBlock = 128;      // AOO format block: frames per network block
    double bufferMs = 10;    // legacy: sink buffer (ms, whole); official: sink latency
    bool dynamicResampling = true;
    int resampleMethod = -1; // official: -1 library default (cubic), 0 hold, 1 linear, 2 cubic
    int resendLimit = -1;    // legacy: <0 as P2Engine (0 when buffer < 3 blocks, else 5)
    bool resend = true;      // official: kAooCtlSetResendData
    int packetSize = 600;    // as P2Engine
};

struct SinkStats {
    uint64_t lost = 0, reordered = 0, resent = 0, gap = 0, dropped = 0, xrun = 0;
    uint64_t underruns = 0, overruns = 0, plays = 0, stops = 0;
};

#if JAE_AOO_OFFICIAL_IMPL
inline const char* implName() { return "official"; }
inline void initLibrary() { aoo_initialize(nullptr); }
inline const char* implVersion() { return "v2.0-pre4 dc2a5be"; }
#else
inline const char* implName() { return "legacy"; }
inline void initLibrary() { aoo_initialize(); }
inline const char* implVersion() { return "sonobus 35f1062 deps/aoo + AooPatch"; }
#endif

class Participant {
public:
    Participant(int self, int count, const PeerConfig& c, Net& net) : self_(self), n_(count), cfg_(c), net_(net) {
        addr_.resize(size_t(n_));
        for (int i = 0; i < n_; ++i) {
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(uint16_t(20000 + i));
            a.sin_addr.s_addr = htonl(0x7f000001u);
            addr_[size_t(i)] = a;
        }
        stats_.resize(size_t(n_));
        ep_.resize(size_t(n_));
        for (int i = 0; i < n_; ++i) ep_[size_t(i)] = Ep{this, i};
        sinks_.assign(size_t(n_), nullptr);
        create();
    }
    ~Participant() { destroy(); }
    Participant(const Participant&) = delete;
    Participant& operator=(const Participant&) = delete;

    // One device period: the input block, then each peer's output block.
    // out[i] for i == self is left untouched. Returns per peer whether AOO
    // reported playable audio for this block (played[i]).
    void txProcess(const float* in, int frames, uint64_t ntp);
    void rxProcess(int peer, float* out, int frames, uint64_t ntp, bool& played);
    void resetup(int maxBlock, bool fixedBlock);  // device buffer change (ASIO reset): setup() again
    void send();  // source and every sink: outgoing packets go to Net::post
    void deliver(int from, const uint8_t* data, int size);
    double fillRatio(int peer);
    double realSampleRate(int peer);
    const SinkStats& stats(int peer) const { return stats_[size_t(peer)]; }

private:
    struct Ep {
        Participant* self;
        int peer;
    };
    void create();
    void destroy();
    int peerOf(const void* address) const {
        auto* a = static_cast<const sockaddr_in*>(address);
        return int(ntohs(a->sin_port)) - 20000;
    }

    int self_, n_;
    PeerConfig cfg_;
    Net& net_;
    std::vector<sockaddr_in> addr_;
    std::vector<Ep> ep_;
    std::vector<SinkStats> stats_;
#if JAE_AOO_OFFICIAL_IMPL
    AooSource* src_ = nullptr;
    std::vector<AooSink*> sinks_;
    static AooInt32 AOO_CALL sendFn(void* user, const AooByte* data, AooInt32 size, const void* address, AooAddrSize,
                                    AooFlag) {
        auto* p = static_cast<Participant*>(user);
        p->net_.post(p->self_, p->peerOf(address), data, size);
        return 0;
    }
    struct EvCtx {
        Participant* p;
        int peer;
        bool active;  // the peer's stream state, from the polled events
    };
    std::vector<EvCtx> evctx_;
    static void AOO_CALL onEvent(void* user, const AooEvent* e, AooThreadLevel) {
        auto* c = static_cast<EvCtx*>(user);
        auto& st = c->p->stats_[size_t(c->peer)];
        switch (e->type) {
            case kAooEventBlockDrop: st.dropped += uint64_t(e->blockDrop.count); break;
            case kAooEventBlockResend: st.resent += uint64_t(e->blockResend.count); break;
            case kAooEventBlockXRun: st.xrun += uint64_t(e->blockXRun.count); break;
            case kAooEventBufferUnderrun: ++st.underruns; break;
            case kAooEventBufferOverrun: ++st.overruns; break;
            case kAooEventStreamState:
                c->active = e->streamState.state == kAooStreamStateActive;
                (c->active ? st.plays : st.stops) += 1;
                break;
            default: break;
        }
    }
#else
    aoo_source* src_ = nullptr;
    std::vector<aoo_sink*> sinks_;
    std::vector<int32_t> srcId_;
    static int32_t reply(void* endpoint, const char* data, int32_t size) {
        auto* e = static_cast<Ep*>(endpoint);
        e->self->net_.post(e->self->self_, e->peer, reinterpret_cast<const uint8_t*>(data), size);
        return size;
    }
    struct EvCtx {
        Participant* p;
        int peer;
    };
    std::vector<EvCtx> evctx_;
    static int32_t onEvents(void* user, const aoo_event** ev, int32_t n) {
        auto* c = static_cast<EvCtx*>(user);
        auto& st = c->p->stats_[size_t(c->peer)];
        for (int32_t i = 0; i < n; ++i) {
            const auto* e = reinterpret_cast<const aoo_source_event*>(ev[i]);
            switch (ev[i]->type) {
                case AOO_SOURCE_ADD_EVENT: c->p->srcId_[size_t(c->peer)] = e->id; break;
                case AOO_SOURCE_STATE_EVENT:
                    (reinterpret_cast<const aoo_source_state_event*>(ev[i])->state == AOO_SOURCE_STATE_PLAY ? st.plays
                                                                                                         : st.stops) += 1;
                    break;
                case AOO_BLOCK_LOST_EVENT: st.lost += uint64_t(reinterpret_cast<const aoo_block_lost_event*>(ev[i])->count); break;
                case AOO_BLOCK_REORDERED_EVENT:
                    st.reordered += uint64_t(reinterpret_cast<const aoo_block_reordered_event*>(ev[i])->count);
                    break;
                case AOO_BLOCK_RESENT_EVENT:
                    st.resent += uint64_t(reinterpret_cast<const aoo_block_resent_event*>(ev[i])->count);
                    break;
                case AOO_BLOCK_GAP_EVENT: st.gap += uint64_t(reinterpret_cast<const aoo_block_gap_event*>(ev[i])->count); break;
                default: break;
            }
        }
        return 1;
    }
#endif
};

#if JAE_AOO_OFFICIAL_IMPL
inline void Participant::create() {
    const AooSetupFlags flags = cfg_.fixedBlock ? kAooFixedBlockSize : 0;
    src_ = AooSource_new(self_);
    AooSource_setup(src_, 1, cfg_.sampleRate, cfg_.maxBlock, flags);
    AooFormatPcm f;
    AooFormatPcm_init(&f, 1, cfg_.sampleRate, cfg_.netBlock, kAooPcmInt16);
    AooSource_setFormat(src_, &f.header);
    AooSource_setDynamicResampling(src_, cfg_.dynamicResampling);
    AooSource_setPacketSize(src_, cfg_.packetSize);
    evctx_.resize(size_t(n_));
    for (int i = 0; i < n_; ++i) {
        if (i == self_) continue;
        AooEndpoint ep{&addr_[size_t(i)], AooAddrSize(sizeof(sockaddr_in)), self_};  // the peer's sink for us has id self_
        AooSource_addSink(src_, &ep, kAooTrue);
        auto* s = AooSink_new(i);  // our sink for peer i: id i (the peer's source id)
        AooSink_setup(s, 1, cfg_.sampleRate, cfg_.maxBlock, flags);
        AooSink_setLatency(s, cfg_.bufferMs / 1000.0);
        AooSink_setDynamicResampling(s, cfg_.dynamicResampling);
        if (cfg_.resampleMethod >= 0) AooSink_setResampleMethod(s, AooResampleMethod(cfg_.resampleMethod));
        AooSink_setResendData(s, cfg_.resend);
        AooSink_setPacketSize(s, cfg_.packetSize);
        evctx_[size_t(i)] = EvCtx{this, i, false};
        AooSink_setEventHandler(s, &Participant::onEvent, &evctx_[size_t(i)], kAooEventModePoll);
        sinks_[size_t(i)] = s;
    }
    AooSource_startStream(src_, 0, nullptr);
}
inline void Participant::resetup(int maxBlock, bool fixedBlock) {
    cfg_.maxBlock = maxBlock;
    cfg_.fixedBlock = fixedBlock;
    const AooSetupFlags flags = fixedBlock ? kAooFixedBlockSize : 0;
    AooSource_setup(src_, 1, cfg_.sampleRate, maxBlock, flags);
    for (auto* s : sinks_)
        if (s) AooSink_setup(s, 1, cfg_.sampleRate, maxBlock, flags);
}
inline void Participant::destroy() {
    for (auto* s : sinks_)
        if (s) AooSink_free(s);
    if (src_) AooSource_free(src_);
}
inline void Participant::txProcess(const float* in, int frames, uint64_t ntp) {
    AooSample* ch[1] = {const_cast<AooSample*>(in)};
    AooSource_process(src_, ch, frames, ntp);
    AooSource_pollEvents(src_);
}
inline void Participant::rxProcess(int peer, float* out, int frames, uint64_t ntp, bool& played) {
    auto* s = sinks_[size_t(peer)];
    AooSample* ch[1] = {out};
    const AooError r = AooSink_process(s, ch, frames, ntp, nullptr, nullptr);
    AooSink_pollEvents(s);
    // The official sink zeroes the block and returns kAooOk whenever it has
    // a source; a block is "played" when the source's stream is active
    // after this block's events (active from the first decoded block,
    // inactive from the block that ran out).
    played = r == kAooOk && evctx_[size_t(peer)].active;
}
inline void Participant::send() {
    AooSource_send(src_, &Participant::sendFn, this);
    for (auto* s : sinks_)
        if (s) AooSink_send(s, &Participant::sendFn, this);
}
inline void Participant::deliver(int from, const uint8_t* data, int size) {
    AooMsgType type;
    AooId id;
    AooInt32 off;
    if (aoo_parsePattern(data, size, &type, &id, &off) != kAooOk) return;
    const void* a = &addr_[size_t(from)];
    if (type == kAooMsgTypeSource) {
        if (id == self_) AooSource_handleMessage(src_, data, size, a, sizeof(sockaddr_in));
    } else if (type == kAooMsgTypeSink && id >= 0 && id < n_ && sinks_[size_t(id)]) {
        AooSink_handleMessage(sinks_[size_t(id)], data, size, a, sizeof(sockaddr_in));
    }
}
inline double Participant::fillRatio(int peer) {
    AooEndpoint ep{&addr_[size_t(peer)], AooAddrSize(sizeof(sockaddr_in)), peer};
    double r = -1;
    AooSink_getBufferFillRatio(sinks_[size_t(peer)], &ep, &r);
    return r;
}
inline double Participant::realSampleRate(int peer) {
    AooSampleRate sr = 0;
    AooSink_getRealSampleRate(sinks_[size_t(peer)], &sr);
    return sr;
}
#else
inline void Participant::create() {
    src_ = aoo_source_new(self_);
    aoo_source_setup(src_, cfg_.sampleRate, cfg_.maxBlock, 1);
    aoo_format_pcm f{};
    f.header.codec = AOO_CODEC_PCM;
    f.header.samplerate = cfg_.sampleRate;
    f.header.nchannels = 1;
    f.header.blocksize = cfg_.netBlock;
    f.bitdepth = AOO_PCM_INT16;
    aoo_source_set_format(src_, &f.header);
    int dyn = cfg_.dynamicResampling ? 1 : 0;
    aoo_source_set_option(src_, aoo_opt_dynamic_resampling, &dyn, sizeof(dyn));
    aoo_source_set_packetsize(src_, cfg_.packetSize);
    int32_t resendLimit = cfg_.resendLimit;
    if (resendLimit < 0) resendLimit = cfg_.bufferMs * cfg_.sampleRate / 1000.0 < 3.0 * cfg_.netBlock ? 0 : 5;
    srcId_.assign(size_t(n_), -1);
    evctx_.resize(size_t(n_));
    for (int i = 0; i < n_; ++i) {
        if (i == self_) continue;
        aoo_source_add_sink(src_, &ep_[size_t(i)], self_, &Participant::reply);
        auto* s = aoo_sink_new(i);
        aoo_sink_setup(s, cfg_.sampleRate, cfg_.maxBlock, 1);
        aoo_sink_set_buffersize(s, int32_t(cfg_.bufferMs + 0.5));
        aoo_sink_set_option(s, aoo_opt_dynamic_resampling, &dyn, sizeof(dyn));
        aoo_sink_set_option(s, aoo_opt_resend_limit, &resendLimit, sizeof(resendLimit));
        evctx_[size_t(i)] = EvCtx{this, i};
        sinks_[size_t(i)] = s;
    }
    aoo_source_start(src_);
}
inline void Participant::resetup(int maxBlock, bool fixedBlock) {
    cfg_.maxBlock = maxBlock;
    cfg_.fixedBlock = fixedBlock;
    aoo_source_setup(src_, cfg_.sampleRate, maxBlock, 1);
    for (auto* s : sinks_)
        if (s) aoo_sink_setup(s, cfg_.sampleRate, maxBlock, 1);
}
inline void Participant::destroy() {
    for (auto* s : sinks_)
        if (s) aoo_sink_free(s);
    if (src_) aoo_source_free(src_);
}
inline void Participant::txProcess(const float* in, int frames, uint64_t ntp) {
    const aoo_sample* ch[1] = {in};
    aoo_source_process(src_, ch, frames, ntp);
    aoo_source_handle_events(src_, [](void*, const aoo_event**, int32_t) -> int32_t { return 1; }, nullptr);
}
inline void Participant::rxProcess(int peer, float* out, int frames, uint64_t ntp, bool& played) {
    auto* s = sinks_[size_t(peer)];
    aoo_sample* ch[1] = {out};
    played = aoo_sink_process(s, ch, frames, ntp) > 0;
    aoo_sink_handle_events(s, &Participant::onEvents, &evctx_[size_t(peer)]);
}
inline void Participant::send() {
    aoo_source_send(src_);
    for (auto* s : sinks_)
        if (s) aoo_sink_send(s);
}
inline void Participant::deliver(int from, const uint8_t* data, int size) {
    int32_t type = -1, id = -1;
    if (!aoo_parse_pattern(reinterpret_cast<const char*>(data), size, &type, &id)) return;
    if (type == AOO_TYPE_SOURCE) {
        if (id == self_) aoo_source_handle_message(src_, reinterpret_cast<const char*>(data), size, &ep_[size_t(from)], &Participant::reply);
    } else if (type == AOO_TYPE_SINK && id >= 0 && id < n_ && sinks_[size_t(id)]) {
        aoo_sink_handle_message(sinks_[size_t(id)], reinterpret_cast<const char*>(data), size, &ep_[size_t(from)], &Participant::reply);
    }
}
inline double Participant::fillRatio(int peer) {
    float r = -1;
    if (srcId_[size_t(peer)] < 0) return -1;
    aoo_sink_get_sourceoption(sinks_[size_t(peer)], &ep_[size_t(peer)], srcId_[size_t(peer)], aoo_opt_buffer_fill_ratio, &r, sizeof(r));
    return r;
}
inline double Participant::realSampleRate(int) { return 0; }
#endif

}  // namespace aoobench
