// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 锁（docs/api/service-api.md 3.7）：同一个文件同一时间只让一个人改。锁属于一次登录（一个令牌），
// 一段时间没续期就失效；退出登录、令牌过期或作废时它的锁一起解开。锁的是文件：几个工位共用一个
// 流程文件时，锁住其中一个工位的流程就锁住了这个文件。
#pragma once

#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "api_json.h"

namespace oi {
namespace station {

enum class LockTarget { kStationFile, kFlow };

// "station_file"、"flow"。
const char* lockTargetName(LockTarget target);

struct LockInfo {
    std::string id;  // 这次锁定的编号（32 位十六进制随机串）；续期不变
    LockTarget target = LockTarget::kFlow;
    std::string path;                   // 锁住的文件，见 displayPath()
    std::vector<std::string> stations;  // 用这个文件的工位；工位文件的锁为空
    std::string user;                   // 谁锁的
    std::string client;                 // 从哪台电脑来的（客户端地址）
    std::chrono::system_clock::time_point acquired_at;
    std::chrono::system_clock::time_point expires_at;
};

// 3.7 的 lock 对象。
Json lockToJson(const LockInfo& lock);

// 锁的变化：锁定、解锁、过期、令牌失效、被管理员解开（续期不算）。
class LockListener {
public:
    virtual ~LockListener() = default;
    // lock 为空表示解开了。在 LockManager 的锁里调用，这样几次变化的先后不会乱；不要回头调
    // LockManager。
    virtual void onLock(LockTarget target, const std::string& path,
                        const std::vector<std::string>& stations, const LockInfo* lock,
                        std::chrono::system_clock::time_point time) = 0;
};

struct LockManagerOptions {
    std::chrono::seconds lifetime{120};  // 这么久没续期就失效
    LockListener* listener = nullptr;
    std::function<std::chrono::system_clock::time_point()> clock;  // 空时用系统时钟
};

// 所有方法都可以从多个线程同时调用。过期的锁在 sweep() 去掉之前就当作没有了。
class LockManager {
public:
    explicit LockManager(LockManagerOptions options);

    enum class Result {
        kOk,
        kNotLocked,      // 没人锁着（或按编号操作时这一把已不在）
        kLockedByOther,  // 锁在别的令牌手里（或按编号续期时现在是另一把锁）
        kInternal,       // 生成锁编号的系统随机数调用失败
    };

    // 锁定，或者续期自己的锁（同一个令牌再锁一次，stations 换成新的）。锁在别人手里时返回
    // kLockedByOther，*out 是那把锁；成功时 *out 是自己的锁。
    Result acquire(LockTarget target, const std::string& path, std::vector<std::string> stations,
                   const std::string& token, const std::string& user, const std::string& client,
                   LockInfo* out);

    // 按编号续期：现在没过期的锁编号相同且令牌相同时续期（stations 换成新的），返回 kOk 和 *out；
    // 现在有别的锁（不管是不是同一令牌）返回 kLockedByOther 和 *out；没有锁返回 kNotLocked。
    // 不新建锁。
    Result renew(LockTarget target, const std::string& path, std::vector<std::string> stations,
                 const std::string& token, const std::string& id, LockInfo* out);

    // 解开自己的锁。没人锁着返回 kNotLocked；锁在别人手里返回 kLockedByOther，*holder 是那把锁，
    // 不解开。
    Result release(LockTarget target, const std::string& path, const std::string& token,
                   LockInfo* holder);

    // 按编号解锁：现在没过期的锁编号相同时，自己的直接解开（*broken = false）；别人的在
    // allow_break 为 true 时解开（*broken = true，*out 是被解开的锁），否则返回 kLockedByOther
    // 和 *out。没有锁或编号对不上时返回 kNotLocked，不动现在的锁。
    Result releaseById(LockTarget target, const std::string& path, const std::string& token,
                       const std::string& id, bool allow_break, LockInfo* out, bool* broken);

    // 不管是谁的都解开（管理员用）。没人锁着时返回 false。
    bool breakLock(LockTarget target, const std::string& path, LockInfo* broken);

    // 保存以前查：kOk 表示这个令牌持有这个文件的锁；kLockedByOther 时 *holder 是那把锁。
    Result check(LockTarget target, const std::string& path, const std::string& token,
                 LockInfo* holder) const;

    // 解开这个令牌的所有锁（退出登录）。
    void releaseToken(const std::string& token);

    // 去掉过期的锁，以及 token_valid 返回 false 的令牌（过期、作废）的锁。服务每秒调用一次。
    // token_valid 在 LockManager 的锁里调用。
    void sweep(const std::function<bool(const std::string& token)>& token_valid);

    // 现在的锁（不含过期的），按锁定的先后。
    std::vector<LockInfo> list() const;

private:
    using TimePoint = std::chrono::system_clock::time_point;
    struct Entry {
        LockInfo info;
        std::string token;
    };

    TimePoint now() const;
    // 这个文件的锁（可能已经过期）在 entries_ 里的位置；没有时返回 entries_.size()。
    std::size_t indexOf(LockTarget target, const std::string& path) const;
    void notify(const LockInfo& about, const LockInfo* lock, TimePoint t) const;

    const LockManagerOptions options_;
    mutable std::mutex mutex_;
    std::vector<Entry> entries_;  // 按锁定的先后
};

}  // namespace station
}  // namespace oi
