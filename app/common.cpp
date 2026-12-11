// SPDX-License-Identifier: Apache-2.0
#include "common.h"
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <mutex>

namespace hp {

std::string utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(size_t(std::max(n, 0)), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring wide(std::string_view text) {
    if (text.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
    std::wstring out(size_t(std::max(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), out.data(), n);
    return out;
}

std::string lower(std::string text) {
    for (char& c : text) c = char(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

bool icontains(const std::string& haystack, const std::string& needle) {
    if (needle.empty()) return false;
    return lower(haystack).find(lower(needle)) != std::string::npos;
}

bool iequals(const std::string& a, const std::string& b) { return lower(a) == lower(b); }

std::string trim(std::string text) {
    const auto space = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!text.empty() && space(text.back())) text.pop_back();
    size_t start = 0;
    while (start < text.size() && space(text[start])) ++start;
    return text.substr(start);
}

namespace {
constexpr uintmax_t kMaxLogBytes = 4 * 1024 * 1024;
std::mutex logMutex;
std::filesystem::path logFile;
std::ofstream logStream;
uintmax_t logBytes = 0;

void rotateAndOpenLocked() {
    if (logStream.is_open()) logStream.close();
    if (logFile.empty()) return;
    std::error_code ec;
    const bool exists = std::filesystem::exists(logFile, ec);
    uintmax_t size = exists ? std::filesystem::file_size(logFile, ec) : 0;
    if (exists && !ec && size > kMaxLogBytes) {
        auto old = logFile;
        old += L".old";
        std::filesystem::remove(old, ec);
        std::filesystem::rename(logFile, old, ec);
        size = 0;
    }
    logStream.open(logFile, std::ios::binary | std::ios::app);
    logBytes = size;
}
}

void logOpen(const std::filesystem::path& file) {
    std::lock_guard lock(logMutex);
    logFile = file;
    rotateAndOpenLocked();
}

std::filesystem::path logPath() {
    std::lock_guard lock(logMutex);
    return logFile;
}

void logLine(const std::string& text) {
    std::lock_guard lock(logMutex);
    if (logFile.empty()) return;
    if (!logStream.is_open() || logBytes > kMaxLogBytes) rotateAndOpenLocked();
    if (!logStream.is_open()) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    char stamp[48];
    const int n = std::snprintf(stamp, sizeof(stamp), "%04u-%02u-%02u %02u:%02u:%02u.%03u ", t.wYear, t.wMonth, t.wDay,
                                t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    logStream << stamp << text << "\r\n";
    logStream.flush();
    if (n > 0) logBytes += uintmax_t(n) + text.size() + 2;
}

std::string hresultText(long hr) {
    char text[32];
    std::snprintf(text, sizeof(text), "0x%08lX", static_cast<unsigned long>(hr));
    return text;
}

std::string fmt1(double value) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.1f", value);
    return text;
}

}  // namespace hp
