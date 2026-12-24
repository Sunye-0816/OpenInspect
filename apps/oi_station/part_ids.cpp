// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "part_ids.h"

#include <chrono>
#include <utility>
#include <vector>

#include "utf8_text.h"

namespace oi {
namespace station {
namespace {

std::int64_t steadyNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

bool PartIds::isValid(const std::string& part_id) {
    if (part_id.empty() || part_id.size() > kMaxBytes) return false;
    std::vector<char32_t> chars;
    if (!decodeUtf8(part_id, &chars)) return false;
    for (const char32_t c : chars) {
        if (c < 0x20 || (c >= 0x7F && c < 0xA0)) return false;
    }
    return true;
}

std::string PartIds::fromText(const std::string& text) {
    static constexpr const char* kSpaces = " \t\r\n\v\f";
    const std::size_t begin = text.find_first_not_of(kSpaces);
    if (begin == std::string::npos) return {};
    std::string line = text.substr(begin, text.find('\n', begin) - begin);
    line.erase(line.find_last_not_of(kSpaces) + 1);
    return isValid(line) ? line : std::string();
}

void PartIds::set(const std::string& station, const std::string& part_id, std::int64_t time_ns) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& entries = pending_[station];
    entries.push_back({time_ns, part_id});
    if (entries.size() > kMaxPending) entries.pop_front();
}

void PartIds::set(const std::string& station, const std::string& part_id) {
    set(station, part_id, steadyNowNs());
}

std::string PartIds::take(const std::string& station, std::int64_t frame_time_ns) {
    if (frame_time_ns <= 0) frame_time_ns = steadyNowNs();
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = pending_.find(station);
    std::string taken;
    if (it == pending_.end()) return taken;
    auto& entries = it->second;
    while (!entries.empty() && entries.front().time_ns <= frame_time_ns) {
        taken = std::move(entries.front().part_id);
        entries.pop_front();
    }
    return taken;
}

std::string PartIds::next(const std::string& station) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = pending_.find(station);
    return it == pending_.end() || it->second.empty() ? std::string() : it->second.back().part_id;
}

void PartIds::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    pending_.clear();
}

}  // namespace station
}  // namespace oi
