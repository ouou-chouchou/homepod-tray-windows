// SPDX-License-Identifier: Apache-2.0
// Optional local monitor: plays the captured mix on the default render
// device. Drift against the capture clock is absorbed by trimming / waiting,
// never by failing the session.
#pragma once
#include "capture.h"
#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace hp {

class LocalOutput {
public:
    LocalOutput(PcmRing* ring, std::string cableKeyword);
    ~LocalOutput();
    void start();
    void stop();
    std::string problem() const;
private:
    void run();
    void setProblem(const std::string& text);
    PcmRing* ring_;
    std::string cable_;
    std::thread worker_;
    std::atomic<bool> stop_{false};
    HANDLE wake_ = nullptr;
    mutable std::mutex mutex_;
    std::string problem_;
};

}  // namespace hp
