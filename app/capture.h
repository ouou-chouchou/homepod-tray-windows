// SPDX-License-Identifier: Apache-2.0
// Audio capture: one dedicated, event-driven, MMCSS-boosted thread.
//
// Sources are either the process trees of the selected applications
// (Windows process-loopback) or the virtual cable's recording endpoint
// ("CABLE Output"). Every source is converted to float stereo, resampled
// to 44.1 kHz with a drift-corrected ratio, mixed, and pushed into the
// network ring (and the optional local-monitor ring).
//
// Nothing slow runs on this thread: process enumeration and routing checks
// happen on the engine's monitor thread, which only hands over a PID list.
#pragma once
#include "config.h"
#include "ring_buffer.h"
#include <windows.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hp {

using PcmRing = fxchain::RingBuffer<int16_t>;

class Capture {
public:
    struct Stats {
        uint64_t packets = 0;
        uint64_t discontinuities = 0;
        uint64_t droppedFrames = 0;     // frames discarded because a ring was full
        uint64_t sourceErrors = 0;
        int sources = 0;
        int liveSources = 0;
        double adjustPpm = 0;
        double peakDbfs = -144.0;       // recent audio peak (-144 = silence)
        std::string formats;            // e.g. "48000Hz float 2ch"
    };
    struct Target { DWORD pid; std::string exe; };

    Capture(PcmRing* network, PcmRing* local);
    ~Capture();
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;

    void start(Source source, const std::string& cableKeyword, double targetBufferSec = 0.20);
    void stop();
    void setTargets(std::vector<Target> targets);    // Source::Apps
    // Set by the network thread: true while the sender is consuming the
    // ring at wire rate (drift control is only meaningful then).
    void setNetworkPlaying(bool playing) { networkPlaying_ = playing; }
    void setNetworkEnabled(bool enabled) { networkEnabled_ = enabled; }

    bool flowing() const { return flowing_; }       // audio packets arrived recently
    Stats stats() const;
    std::string problem() const;                    // last persistent error, empty if fine

private:
    struct Src;
    struct ReconcileState;
    void run();
    void reconcile(std::vector<std::unique_ptr<Src>>& sources, ReconcileState& state);
    void setProblem(const std::string& text);

    PcmRing* network_;
    PcmRing* local_;
    Source source_ = Source::Apps;
    std::string cable_;
    double targetBufferSec_ = 0.20;
    std::thread worker_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> flowing_{false};
    std::atomic<bool> networkPlaying_{false};
    std::atomic<bool> networkEnabled_{true};
    HANDLE wake_ = nullptr;
    mutable std::mutex mutex_;
    std::vector<Target> targets_;
    bool targetsDirty_ = false;
    Stats stats_;
    std::string problem_;
};

}  // namespace hp
