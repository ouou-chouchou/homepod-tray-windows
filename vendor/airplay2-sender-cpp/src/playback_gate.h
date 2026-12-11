// SPDX-License-Identifier: Apache-2.0
// Added for HomePodTray: sender-side prebuffer gate for live capture.
#pragma once
#include <cstddef>

namespace fxchain {
// Live capture arrives in bursts. The gate keeps the sender sending silence
// until enough audio is queued to ride out scheduling jitter, and re-primes
// after a real underflow instead of producing many tiny gaps.
class PlaybackGate {
public:
    enum class State { Idle, Priming, Playing };
    static constexpr size_t prebufferFrames = 8820;   // 200 ms at 44.1 kHz
    bool ready(size_t availableFrames, bool active) {
        if (!active) { state_ = State::Idle; return false; }
        if (state_ != State::Playing) {
            state_ = State::Priming;
            if (availableFrames >= prebufferFrames) state_ = State::Playing;
        }
        return state_ == State::Playing;
    }
    void underflow() { state_ = State::Priming; }
    State state() const { return state_; }
private:
    State state_ = State::Idle;
};
}
