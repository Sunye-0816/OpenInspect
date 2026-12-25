// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "log_tail.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <vector>

namespace oi {
namespace station {
namespace {

constexpr std::uint64_t kMaxLogBytes = 1024 * 1024;

}  // namespace

void readLogTail(const std::string& utf8_path, std::size_t lines, Json* out, bool* truncated) {
    *out = Json::array();
    *truncated = false;
    std::ifstream file(std::filesystem::u8path(utf8_path), std::ios::binary);
    if (!file) return;
    file.seekg(0, std::ios::end);
    const auto size = static_cast<std::uint64_t>(file.tellg());
    const std::uint64_t skipped = size > kMaxLogBytes ? size - kMaxLogBytes : 0;
    file.seekg(static_cast<std::streamoff>(skipped));
    std::vector<std::string> all;
    for (std::string line; std::getline(file, line);) {
        while (!line.empty() && line.back() == '\r') line.pop_back();
        // 进度条用回车反复重写同一行，只留最后的样子。
        const std::size_t rewritten = line.rfind('\r');
        all.push_back(rewritten == std::string::npos ? line : line.substr(rewritten + 1));
    }
    if (skipped > 0 && !all.empty()) all.erase(all.begin());  // 第一行可能不完整
    const std::size_t first = all.size() > lines ? all.size() - lines : 0;
    *truncated = skipped > 0 || first > 0;
    for (std::size_t i = first; i < all.size(); ++i) out->push_back(all[i]);
}

}  // namespace station
}  // namespace oi
