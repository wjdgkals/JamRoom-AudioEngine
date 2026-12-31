// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// BL-057: what the operator typed, from the thread that reads the console (or
// a signal handler) to the loop that acts on it. A Stop is never lost to a key
// typed right after it, comes before what is still waiting and drops what was
// typed before it; nor is the end of the session lost. Of other keys only the latest
// counts, as before.
#include <atomic>

namespace jamroom::audio::p2 {

class OperatorKeys {
public:
    void put(char c) noexcept {
        if (c == 's') {
            key_ = 0;  // first: an r typed before the s is not done after it
            stop_ = true;
        } else if (c == 'q') {
            quit_ = true;
        } else {
            key_ = c;
        }
    }
    // The next key, 0: none.
    char take() noexcept {
        if (stop_.exchange(false)) return 's';
        if (quit_.exchange(false)) return 'q';
        return key_.exchange(0);
    }

private:
    static_assert(std::atomic<char>::is_always_lock_free && std::atomic<bool>::is_always_lock_free);  // signal handler
    std::atomic<bool> stop_{false}, quit_{false};
    std::atomic<char> key_{0};
};

}  // namespace jamroom::audio::p2
