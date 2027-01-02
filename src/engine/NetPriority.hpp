// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// BL-052 (docs/PRIORITY_BL052.md): asks the system to mark what a socket sends
// to one address as live sound. A home router, above all a wireless one, may
// then send it before a file upload that is waiting at the same time.
//
// The sound does not depend on it: a system that does not know it, refuses or
// takes long leaves the packets as they were. Only the destructor waits for a
// call that is being made, as long as it takes. "Accepted" is what the system said,
// not that a packet was marked on the way, or that a router looks at it.
//
// Windows does not let a program mark packets itself (it ignores IP_TOS); its
// QoS service (qwave.dll) does it per destination. Those calls can take long,
// so they are made on a thread of their own, which only exists while the option
// is on: neither the owner, whose heartbeat the engine needs, nor a worker waits.
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <system_error>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace jamroom::audio::p2 {

class NetPriority {
public:
#ifdef _WIN32
    using Sock = SOCKET;
#else
    using Sock = int;
#endif
    // What does the work. `slow`: on a thread of its own, on which all three are called.
    struct Api {
        void* ctx{};
        bool (*open)(void*){};  // once, before the first add
        bool (*add)(void*, Sock, const sockaddr_in&){};
        void (*close)(void*){};  // only after an open that succeeded
        bool slow{};
    };
    struct State { unsigned asked{}, accepted{}, refused{}; };  // the rest has no answer yet

    NetPriority() : api_(system()) {}
    explicit NetPriority(const Api& api) : api_(api) {}
    NetPriority(const NetPriority&) = delete;
    NetPriority& operator=(const NetPriority&) = delete;
    // Before the sockets are closed. Waits for a call that is being made.
    ~NetPriority() {
        { std::lock_guard<std::mutex> g(m_); quit_ = true; }
        more_.notify_one();
        if (thread_.joinable()) thread_.join();
        else if (opened_ == 1 && api_.close) api_.close(api_.ctx);
    }

    // Owner. The same socket and address again: asked again only if it was refused
    // (the network may have been away). A system without the service is asked for it once.
    void add(Sock s, const sockaddr_in& to) {
        std::size_t i = 0;
        while (i < known_ && !(flows_[i].s == s && flows_[i].to.sin_port == to.sin_port && flows_[i].to.sin_addr.s_addr == to.sin_addr.s_addr)) ++i;
        if (i < known_) {
            int no = -1;
            if (!flows_[i].answer.compare_exchange_strong(no, 0)) return;
            --refused_;
        } else {
            ++asked_;
            if (known_ == most) { ++refused_; return; }
            flows_[i].s = s;
            flows_[i].to = to;
            ++known_;
        }
        if (!api_.slow) { ask(flows_[i]); return; }
        if (!thread_.joinable()) {
            try {
                thread_ = std::thread([this] { loop(); });
            } catch (const std::system_error&) {  // no thread to be had: without it, then
                tell(flows_[i], false);
                return;
            }
        }
        { std::lock_guard<std::mutex> g(m_); queue_.push_back(&flows_[i]); }
        more_.notify_one();
    }
    // Any thread. Addresses, each counted once.
    State state() const noexcept {
        const unsigned yes = accepted_.load(), no = refused_.load();
        return {asked_.load(), yes, no};  // last: never fewer than the answers
    }

    static constexpr std::size_t most = 64;  // addresses in one session; those of peers that left count, more are refused

private:
    struct Flow {
        Sock s{};
        sockaddr_in to{};
        std::atomic<int> answer{};  // 0 none yet, 1 accepted, -1 refused: the owner may ask again
    };
    void tell(Flow& f, bool yes) noexcept {
        ++(yes ? accepted_ : refused_);
        f.answer.store(yes ? 1 : -1);
    }
    void ask(Flow& f) {
        if (!opened_) opened_ = !api_.open || api_.open(api_.ctx) ? 1 : -1;
        tell(f, opened_ == 1 && api_.add(api_.ctx, f.s, f.to));
    }
    void loop() {
        std::unique_lock<std::mutex> g(m_);
        for (;;) {
            more_.wait(g, [this] { return quit_ || !queue_.empty(); });
            if (quit_) break;
            Flow& f = *queue_.front();
            queue_.pop_front();
            g.unlock();
            ask(f);
            g.lock();
        }
        g.unlock();
        if (opened_ == 1 && api_.close) api_.close(api_.ctx);
    }

#ifdef _WIN32
    // qos2.h by name: Windows Server has no qwave.dll unless it is added, and
    // a program linked to it would not start there.
    struct Qwave {
        struct Version { USHORT major, minor; };
        HMODULE dll{};
        HANDLE handle{};
        BOOL(WINAPI* create)(Version*, HANDLE*){};
        BOOL(WINAPI* addFlow)(HANDLE, SOCKET, sockaddr*, int, DWORD, UINT32*){};
        BOOL(WINAPI* closeHandle)(HANDLE){};
        template <class F> bool find(F& f, const char* name) {
            f = reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(dll, name)));
            return f != nullptr;
        }
        bool open() {
            dll = LoadLibraryExW(L"qwave.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!dll) return false;
            Version v{1, 0};
            if (find(create, "QOSCreateHandle") && find(addFlow, "QOSAddSocketToFlow") && find(closeHandle, "QOSCloseHandle") && create(&v, &handle)) return true;
            FreeLibrary(dll);
            dll = nullptr;
            return false;
        }
        bool add(SOCKET s, const sockaddr_in& to) const {
            constexpr int voice = 4;             // QOSTrafficTypeVoice
            constexpr DWORD nonAdaptive = 2;     // QOS_NON_ADAPTIVE_FLOW: no probe packets, no advice about the rate
            sockaddr_in a = to;
            UINT32 flow = 0;                     // a new one
            return addFlow(handle, s, reinterpret_cast<sockaddr*>(&a), voice, nonAdaptive, &flow) != FALSE;
        }
        void close() {
            closeHandle(handle);  // ends its flows
            FreeLibrary(dll);
        }
    };
    Qwave qwave_;
    Api system() noexcept {
        return {&qwave_, [](void* q) { return static_cast<Qwave*>(q)->open(); }, [](void* q, Sock s, const sockaddr_in& to) { return static_cast<Qwave*>(q)->add(s, to); },
                [](void* q) { static_cast<Qwave*>(q)->close(); }, true};
    }
#else
    // For all the socket sends: DSCP 46, expedited forwarding.
    static Api system() noexcept {
        return {nullptr, nullptr, [](void*, Sock s, const sockaddr_in&) {
            const int tos = 46 << 2;
            return ::setsockopt(s, IPPROTO_IP, IP_TOS, &tos, sizeof tos) == 0;
        }, nullptr, false};
    }
#endif
    const Api api_;
    std::array<Flow, most> flows_{};
    std::size_t known_{};      // owner: of flows_
    int opened_{};             // the thread that calls: 0 not yet, 1 yes, -1 it cannot be
    std::atomic<unsigned> asked_{}, accepted_{}, refused_{};
    std::mutex m_;
    std::condition_variable more_;
    std::deque<Flow*> queue_;
    bool quit_{};
    std::thread thread_;
};

}  // namespace jamroom::audio::p2
