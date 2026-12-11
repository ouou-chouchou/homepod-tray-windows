// SPDX-License-Identifier: Apache-2.0
// Small shared helpers: UTF-8/UTF-16 conversion, case folding, logging.
#pragma once
#include <filesystem>
#include <string>
#include <string_view>

namespace hp {

inline constexpr const char* kAppVersion = "0.2.2";

std::string utf8(std::wstring_view text);
std::wstring wide(std::string_view text);
std::string lower(std::string text);
bool icontains(const std::string& haystack, const std::string& needle);
bool iequals(const std::string& a, const std::string& b);
std::string trim(std::string text);

// Thread-safe append-only diagnostic log. Rotated once at start-up when it
// grows beyond a few megabytes so it never fills the disk.
void logOpen(const std::filesystem::path& file);
void logLine(const std::string& text);
std::filesystem::path logPath();

std::string hresultText(long hr);
std::string fmt1(double value);   // one decimal place

}  // namespace hp
