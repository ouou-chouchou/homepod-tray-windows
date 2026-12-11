// SPDX-License-Identifier: Apache-2.0
// Session engine: owns capture, the optional local monitor, the AirPlay
// sender (on its own network thread) and a low-priority monitor thread.
//
// Reconnect policy: network failures (socket errors, timeouts, refused
// connections) are retried with back-off when enabled. A clean close by the
// HomePod is NOT retried, because that is what happens when a phone or
// another computer takes the speaker over; we never fight the user for it.
#pragma once
#include "capture.h"
#include "config.h"
#include "local_output.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hp {

struct EngineStatus {
    enum class State { Idle, Connecting, Waiting, Streaming, Reconnecting, Error };
    State state = State::Idle;
    Output output = Output::HomePodOnly;   // active session's output mode
    int localBufferMs = 200;               // active session's local ring target
    int protocolLatencyMs = 1500;          // active session's AirPlay timeline latency
    std::string headline = "未连接";
    std::string detail;
    std::vector<std::string> warnings;
    double bufferMs = 0;
    double ppm = 0;
    uint64_t underflows = 0;
    uint64_t retransmits = 0;
    uint64_t droppedFrames = 0;
    int reconnects = 0;
    std::string format;
};

enum class FailureKind { Network, ClosedByDevice, Fatal };
// Maps raw RaopSender / Winsock error text into a user-friendly Chinese message and retry category.
std::string classifyFailure(const std::string& raw, FailureKind& kind);

class Engine {
public:
    Engine();
    ~Engine();
    void start(const Config& config);   // (re)starts a session
    void requestStop();                 // non-blocking user disconnect (for UI responsiveness)
    void stop();                        // blocking disconnect: TEARDOWN + join worker
    bool running() const { return running_; }
    void setVolume(int volume) { volume_ = volume; }
    void setApps(const std::vector<std::string>& apps);
    EngineStatus status() const;

private:
    void session(Config config);
    void network(const Config& config, const LatencyPreset& latency, PcmRing& ring, Capture& capture);
    void monitor(Config config, Capture* capture);
    bool waitFor(std::chrono::milliseconds duration);   // false when stopping
    void publish(EngineStatus::State state, const std::string& headline, const std::string& detail);

    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_{false};
    std::atomic<bool> userStop_{false};
    std::atomic<int> volume_{30};
    std::mutex waitMutex_;
    std::condition_variable waitCv_;

    mutable std::mutex mutex_;
    EngineStatus status_;
    std::vector<std::string> apps_;
    std::vector<std::string> monitorWarnings_;
    Capture* capture_ = nullptr;
    LocalOutput* local_ = nullptr;
};

}  // namespace hp
