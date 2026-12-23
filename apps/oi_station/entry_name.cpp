// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "entry_name.h"

#include <cstddef>
#include <vector>

#include "utf8_text.h"

namespace oi {
namespace station {
namespace {

constexpr std::size_t kMaxChars = 64;
constexpr std::size_t kMaxBytes = 200;

// Windows 看第一个点以前的部分，后面的空格不算："NUL.txt"、"nul .txt" 都是设备。
bool isReservedOnWindows(const std::string& name) {
    std::string stem = foldEntryName(name.substr(0, name.find('.')));
    while (!stem.empty() && stem.back() == ' ') stem.pop_back();
    for (const char* reserved : {"con", "prn", "aux", "nul", "conin$", "conout$"}) {
        if (stem == reserved) return true;
    }
    if (stem.compare(0, 3, "com") != 0 && stem.compare(0, 3, "lpt") != 0) return false;
    const std::string number = stem.substr(3);
    if (number.size() == 1 && number[0] >= '0' && number[0] <= '9') return true;
    // 上标的 ¹、²、³ 也算。
    return number == "\xC2\xB9" || number == "\xC2\xB2" || number == "\xC2\xB3";
}

}  // namespace

bool isValidEntryName(const std::string& name) {
    std::vector<char32_t> chars;
    if (name.empty() || name.size() > kMaxBytes || !decodeUtf8(name, &chars)) return false;
    if (chars.size() > kMaxChars) return false;
    for (const char32_t c : chars) {
        if (c < 0x20 || (c >= 0x7F && c < 0xA0)) return false;
        if (c < 0x80 && std::string("\\/:*?\"<>|").find(static_cast<char>(c)) != std::string::npos)
            return false;
    }
    if (name.front() == '.' || name.front() == ' ') return false;
    if (name.back() == '.' || name.back() == ' ') return false;
    return !isReservedOnWindows(name);
}

std::string foldEntryName(const std::string& name) {
    std::string out = name;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

}  // namespace station
}  // namespace oi
