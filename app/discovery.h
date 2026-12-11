// SPDX-License-Identifier: Apache-2.0
// One-shot mDNS / DNS-SD lookup of AirPlay receivers on the local network.
#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace hp {

struct Receiver {
    std::string name;    // "客厅 HomePod"
    std::string ip;      // IPv4
    uint16_t port = 7000;
    std::string model;   // e.g. AudioAccessory5,1
    std::string label() const;
};

// Blocks for up to ~4 seconds unless cancelled. Requires WSAStartup.
std::vector<Receiver> discoverReceivers(const std::atomic<bool>* cancel = nullptr);

}  // namespace hp
