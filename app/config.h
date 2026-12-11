// SPDX-License-Identifier: Apache-2.0
// Persistent user settings (simple key=value text file, UTF-8).
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace hp {

enum class Source { Apps = 0, CableRecord = 1 };
enum class Output { HomePodOnly = 0, Both = 1, LocalOnly = 2 };
enum class LatencyMode {
    Standard = 0,
    Low = 1,
    UltraLow = 2,
    VeryLow = 3,
    Minimum = 4,
};
inline constexpr int kLatencyModeCount = 5;

struct LatencyPreset {
    int localBufferMs = 200;
    int protocolLatencyMs = 1500;
    int protocolMinMs = 250;
    int protocolMaxMs = 2000;
};
LatencyPreset latencyPreset(LatencyMode mode);

struct Config {
    std::string receiverName;
    std::string receiverIp;
    uint16_t port = 7000;
    std::vector<std::string> apps;       // executable names, e.g. QQMusic.exe
    std::string cable = "CABLE";         // keyword matching the virtual cable endpoints
    Source source = Source::Apps;
    Output output = Output::HomePodOnly;
    LatencyMode latency = LatencyMode::Standard;
    int volume = 30;                     // HomePod volume 0..100
    bool autoReconnect = true;
    bool autoConnect = false;            // connect right after the program starts
    bool autostart = false;              // mirrors the HKCU Run value
    std::string deviceId;                // stable per-install AirPlay sender id
};

// Pure text <-> Config conversion (unit tested).
Config parseConfig(const std::string& text);
std::string serializeConfig(const Config& config);
// Settings written by v0.1.x builds use "receiver=", "capture=", "cable=CABLE Input".
Config parseLegacyConfig(const std::string& text);

bool sameApp(const std::string& a, const std::string& b);
bool containsApp(const std::vector<std::string>& apps, const std::string& exe);
std::string makeDeviceId();

class SettingsStore {
public:
    explicit SettingsStore(std::filesystem::path dir);
    // Loads settings; on first run imports what an older build stored.
    Config load();
    void save(const Config& config);
    const std::filesystem::path& dir() const { return dir_; }
private:
    std::filesystem::path dir_;
};

}  // namespace hp
