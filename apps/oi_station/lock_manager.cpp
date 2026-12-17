// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "lock_manager.h"

#include <cstdint>
#include <utility>

#include "secure_random.h"
#include "time_text.h"

namespace oi {
namespace station {

namespace {

bool generateLockId(std::string* out) {
    std::uint8_t bytes[16];
    if (!secureRandomBytes(bytes, sizeof(bytes)).ok()) return false;
    static constexpr char kHex[] = "0123456789abcdef";
    out->resize(sizeof(bytes) * 2);
    for (std::size_t i = 0; i < sizeof(bytes); ++i) {
        (*out)[2 * i] = kHex[bytes[i] >> 4];
        (*out)[2 * i + 1] = kHex[bytes[i] & 0x0f];
    }
    return true;
}

}  // namespace

const char* lockTargetName(LockTarget target) {
    return target == LockTarget::kStationFile ? "station_file" : "flow";
}

Json lockToJson(const LockInfo& lock) {
    Json j;
    j["id"] = lock.id;
    j["target"] = lockTargetName(lock.target);
    j["path"] = lock.path;
    j["stations"] = Json::array();
    for (const auto& s : lock.stations) j["stations"].push_back(s);
    j["user"] = lock.user;
    j["client"] = lock.client;
    j["acquired_at"] = formatLocalTime(lock.acquired_at);
    j["expires_at"] = formatLocalTime(lock.expires_at);
    return j;
}

LockManager::LockManager(LockManagerOptions options) : options_(std::move(options)) {}

LockManager::TimePoint LockManager::now() const {
    return options_.clock ? options_.clock() : std::chrono::system_clock::now();
}

std::size_t LockManager::indexOf(LockTarget target, const std::string& path) const {
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].info.target == target && entries_[i].info.path == path) return i;
    }
    return entries_.size();
}

void LockManager::notify(const LockInfo& about, const LockInfo* lock, TimePoint t) const {
    if (options_.listener)
        options_.listener->onLock(about.target, about.path, about.stations, lock, t);
}

LockManager::Result LockManager::acquire(LockTarget target, const std::string& path,
                                         std::vector<std::string> stations,
                                         const std::string& token, const std::string& user,
                                         const std::string& client, LockInfo* out) {
    std::lock_guard<std::mutex> lock(mutex_);
    const TimePoint t = now();
    const std::size_t i = indexOf(target, path);
    if (i < entries_.size() && entries_[i].info.expires_at > t) {
        Entry& e = entries_[i];
        if (e.token != token) {
            *out = e.info;
            return Result::kLockedByOther;
        }
        // 续期：不推送。
        e.info.stations = std::move(stations);
        e.info.expires_at = t + options_.lifetime;
        *out = e.info;
        return Result::kOk;
    }
    // 过期了还没被 sweep() 清掉的锁直接换成新的，推一次新锁就够了。
    std::string id;
    if (!generateLockId(&id)) return Result::kInternal;
    if (i < entries_.size()) entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
    Entry e;
    e.info.id = std::move(id);
    e.info.target = target;
    e.info.path = path;
    e.info.stations = std::move(stations);
    e.info.user = user;
    e.info.client = client;
    e.info.acquired_at = t;
    e.info.expires_at = t + options_.lifetime;
    e.token = token;
    entries_.push_back(std::move(e));
    const LockInfo& added = entries_.back().info;
    notify(added, &added, t);
    *out = added;
    return Result::kOk;
}

LockManager::Result LockManager::renew(LockTarget target, const std::string& path,
                                       std::vector<std::string> stations, const std::string& token,
                                       const std::string& id, LockInfo* out) {
    std::lock_guard<std::mutex> lock(mutex_);
    const TimePoint t = now();
    const std::size_t i = indexOf(target, path);
    if (i == entries_.size() || entries_[i].info.expires_at <= t) return Result::kNotLocked;
    Entry& e = entries_[i];
    if (e.info.id != id || e.token != token) {
        *out = e.info;
        return Result::kLockedByOther;
    }
    // 续期：编号和锁定时间不变，不推送。
    e.info.stations = std::move(stations);
    e.info.expires_at = t + options_.lifetime;
    *out = e.info;
    return Result::kOk;
}

LockManager::Result LockManager::release(LockTarget target, const std::string& path,
                                         const std::string& token, LockInfo* holder) {
    std::lock_guard<std::mutex> lock(mutex_);
    const TimePoint t = now();
    const std::size_t i = indexOf(target, path);
    // 过期了的留给 sweep() 去掉并推送。
    if (i == entries_.size() || entries_[i].info.expires_at <= t) return Result::kNotLocked;
    if (entries_[i].token != token) {
        *holder = entries_[i].info;
        return Result::kLockedByOther;
    }
    const LockInfo released = entries_[i].info;
    entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
    notify(released, nullptr, t);
    return Result::kOk;
}

LockManager::Result LockManager::releaseById(LockTarget target, const std::string& path,
                                             const std::string& token, const std::string& id,
                                             bool allow_break, LockInfo* out, bool* broken) {
    if (broken) *broken = false;
    std::lock_guard<std::mutex> lock(mutex_);
    const TimePoint t = now();
    const std::size_t i = indexOf(target, path);
    if (i == entries_.size() || entries_[i].info.expires_at <= t) return Result::kNotLocked;
    if (entries_[i].info.id != id) return Result::kNotLocked;
    const bool is_other = entries_[i].token != token;
    if (is_other && !allow_break) {
        if (out) *out = entries_[i].info;
        return Result::kLockedByOther;
    }
    const LockInfo released = entries_[i].info;
    entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
    notify(released, nullptr, t);
    if (out) *out = released;
    if (broken) *broken = is_other;
    return Result::kOk;
}

bool LockManager::breakLock(LockTarget target, const std::string& path, LockInfo* broken) {
    std::lock_guard<std::mutex> lock(mutex_);
    const TimePoint t = now();
    const std::size_t i = indexOf(target, path);
    if (i == entries_.size() || entries_[i].info.expires_at <= t) return false;
    *broken = entries_[i].info;
    entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
    notify(*broken, nullptr, t);
    return true;
}

LockManager::Result LockManager::check(LockTarget target, const std::string& path,
                                       const std::string& token, LockInfo* holder) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t i = indexOf(target, path);
    if (i == entries_.size() || entries_[i].info.expires_at <= now()) return Result::kNotLocked;
    if (entries_[i].token == token) return Result::kOk;
    *holder = entries_[i].info;
    return Result::kLockedByOther;
}

void LockManager::releaseToken(const std::string& token) {
    std::lock_guard<std::mutex> lock(mutex_);
    const TimePoint t = now();
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->token != token) {
            ++it;
            continue;
        }
        const LockInfo released = it->info;
        it = entries_.erase(it);
        notify(released, nullptr, t);
    }
}

void LockManager::sweep(const std::function<bool(const std::string& token)>& token_valid) {
    std::lock_guard<std::mutex> lock(mutex_);
    const TimePoint t = now();
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->info.expires_at > t && (!token_valid || token_valid(it->token))) {
            ++it;
            continue;
        }
        const LockInfo released = it->info;
        it = entries_.erase(it);
        notify(released, nullptr, t);
    }
}

std::vector<LockInfo> LockManager::list() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const TimePoint t = now();
    std::vector<LockInfo> out;
    for (const auto& e : entries_) {
        if (e.info.expires_at > t) out.push_back(e.info);
    }
    return out;
}

}  // namespace station
}  // namespace oi
