// SPDX-License-Identifier: Apache-2.0
#include "config.h"
#include "common.h"
#include <windows.h>
#include <algorithm>
#include <fstream>
#include <random>
#include <sstream>

namespace hp {
namespace {

int toInt(const std::string& value, int fallback) {
    try {
        size_t used = 0;
        const int n = std::stoi(value, &used);
        return used == value.size() ? n : fallback;
    } catch (...) {
        return fallback;
    }
}

template <class F>
void forEachPair(const std::string& text, F&& f) {
    std::istringstream in(text);
    std::string line;
    bool firstLine = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (firstLine && line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB && static_cast<unsigned char>(line[2]) == 0xBF) {
            line.erase(0, 3);   // UTF-8 BOM
        }
        firstLine = false;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        f(trim(line.substr(0, eq)), trim(line.substr(eq + 1)));
    }
}

std::string sanitizeLineValue(std::string s) {
    s.erase(std::remove_if(s.begin(), s.end(), [](char c) { return c == '\r' || c == '\n'; }), s.end());
    return s;
}

void addApp(Config& c, const std::string& exe) {
    if (!exe.empty() && !containsApp(c.apps, exe)) c.apps.push_back(exe);
}

std::string cableKeyword(std::string value) {
    value = trim(value);
    for (const char* suffix : {" Input", " Output", " input", " output"}) {
        const std::string s = suffix;
        if (value.size() > s.size() && value.compare(value.size() - s.size(), s.size(), s) == 0)
            value.resize(value.size() - s.size());
    }
    return value.empty() ? std::string("CABLE") : value;
}

bool validPort(int p) { return p > 0 && p <= 65535; }

}  // namespace

bool sameApp(const std::string& a, const std::string& b) { return iequals(a, b); }

LatencyPreset latencyPreset(LatencyMode mode) {
    switch (mode) {
    case LatencyMode::Low:      return {60,  500,  250, 1000};
    case LatencyMode::UltraLow: return {40,  250,  100, 500};
    case LatencyMode::VeryLow:  return {25,  150,  50,  300};
    case LatencyMode::Minimum:  return {20,  100,  50,  200};
    case LatencyMode::Standard:
    default:                    return {200, 1500, 250, 2000};
    }
}

bool containsApp(const std::vector<std::string>& apps, const std::string& exe) {
    return std::any_of(apps.begin(), apps.end(), [&](const std::string& a) { return sameApp(a, exe); });
}

Config parseConfig(const std::string& text) {
    Config c;
    forEachPair(text, [&](const std::string& key, const std::string& value) {
        if (key == "receiver_name") c.receiverName = value;
        else if (key == "receiver_ip") c.receiverIp = value;
        else if (key == "port") { const int p = toInt(value, 7000); if (validPort(p)) c.port = uint16_t(p); }
        else if (key == "app") addApp(c, value);
        else if (key == "cable") c.cable = cableKeyword(value);
        else if (key == "source") { const int v = toInt(value, 0); if (v >= 0 && v <= 1) c.source = Source(v); }
        else if (key == "output") { const int v = toInt(value, 0); if (v >= 0 && v <= 2) c.output = Output(v); }
        else if (key == "latency") { const int v = toInt(value, 0); if (v >= 0 && v < kLatencyModeCount) c.latency = LatencyMode(v); }
        else if (key == "volume") c.volume = std::clamp(toInt(value, 30), 0, 100);
        else if (key == "auto_reconnect") c.autoReconnect = value == "1";
        else if (key == "auto_connect") c.autoConnect = value == "1";
        else if (key == "autostart") c.autostart = value == "1";
        else if (key == "device_id") c.deviceId = value;
    });
    return c;
}

std::string serializeConfig(const Config& c) {
    std::ostringstream out;
    out << "receiver_name=" << sanitizeLineValue(c.receiverName) << "\n"
        << "receiver_ip=" << sanitizeLineValue(c.receiverIp) << "\n"
        << "port=" << c.port << "\n"
        << "cable=" << sanitizeLineValue(c.cable) << "\n"
        << "source=" << int(c.source) << "\n"
        << "output=" << int(c.output) << "\n"
        << "latency=" << int(c.latency) << "\n"
        << "volume=" << c.volume << "\n"
        << "auto_reconnect=" << (c.autoReconnect ? 1 : 0) << "\n"
        << "auto_connect=" << (c.autoConnect ? 1 : 0) << "\n"
        << "autostart=" << (c.autostart ? 1 : 0) << "\n"
        << "device_id=" << sanitizeLineValue(c.deviceId) << "\n";
    for (const auto& app : c.apps) out << "app=" << sanitizeLineValue(app) << "\n";
    return out.str();
}

Config parseLegacyConfig(const std::string& text) {
    Config c;
    forEachPair(text, [&](const std::string& key, const std::string& value) {
        if (key == "receiver") c.receiverIp = value;
        else if (key == "port") { const int p = toInt(value, 7000); if (validPort(p)) c.port = uint16_t(p); }
        else if (key == "volume") c.volume = std::clamp(toInt(value, 30), 0, 100);
        else if (key == "cable") c.cable = cableKeyword(value);
        else if (key == "output") { const int v = toInt(value, 0); if (v >= 0 && v <= 2) c.output = Output(v); }
        else if (key == "capture") c.source = toInt(value, 0) == 1 ? Source::CableRecord : Source::Apps;
        else if (key == "app") addApp(c, value);
    });
    return c;
}

std::string makeDeviceId() {
    std::random_device rd;
    std::mt19937 gen(rd() ^ static_cast<unsigned>(GetTickCount64()));
    std::uniform_int_distribution<int> byte(0, 255);
    char text[24];
    // Locally administered, unicast MAC-style identifier.
    const int b0 = (byte(gen) & 0xFC) | 0x02;
    std::snprintf(text, sizeof(text), "%02X:%02X:%02X:%02X:%02X:%02X", b0, byte(gen), byte(gen), byte(gen),
                  byte(gen), byte(gen));
    return text;
}

SettingsStore::SettingsStore(std::filesystem::path dir) : dir_(std::move(dir)) {}

Config SettingsStore::load() {
    auto read = [](const std::filesystem::path& file, std::string& text) {
        std::ifstream in(file, std::ios::binary);
        if (!in) return false;
        std::ostringstream s;
        s << in.rdbuf();
        text = s.str();
        return true;
    };
    std::string text;
    Config config;
    bool found = read(dir_ / L"settings.txt", text);
    if (found) {
        config = parseConfig(text);
    } else {
        // First run of this build: import what an older build stored.
        const auto base = dir_.parent_path();
        for (const wchar_t* old : {L"HomePodTray-v0.1.2", L"HomePodTray-Rebuild", L"HomePodTray"}) {
            if (read(base / old / L"settings.txt", text)) {
                config = parseLegacyConfig(text);
                logLine("Imported settings from " + utf8(old));
                break;
            }
        }
    }
    if (config.deviceId.empty()) {
        config.deviceId = makeDeviceId();
        save(config);
    }
    return config;
}

void SettingsStore::save(const Config& config) {
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
    const auto target = dir_ / L"settings.txt";
    const auto temp = dir_ / L"settings.tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << serializeConfig(config);
        if (!out) { logLine("Failed to write settings"); return; }
    }
    if (!MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        logLine("Failed to replace settings: " + std::to_string(GetLastError()));
}

}  // namespace hp
