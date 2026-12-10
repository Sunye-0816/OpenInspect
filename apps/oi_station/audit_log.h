// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 审计日志（docs/api/service-api.md 第 2 节“审计日志”）：数据目录里的 audit.jsonl，一行一条 JSON，
// 只追加。文件超过上限（默认 10 MiB）时改名为 audit-<年月日>_<时分秒>.jsonl，另起一个新文件。
// 不写密码、令牌和文件内容。服务和命令行管账号都往同一个数据目录里写。
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "api_json.h"
#include "oi/status.h"
#include "users_file.h"

namespace oi {
namespace station {

struct AuditRecord {
    std::string action;         // 例如 "auth.login"、"user.add"
    std::string target;         // 按 action 不同：名字、工位文件路径、工位 ID 等
    std::string result = "ok";  // 成功为 "ok"，失败为错误的 code
    // 谁做的。本机没登录、服务自己、命令行时为空（写成 null）。
    std::optional<std::string> user;
    std::optional<Role> role;
    // 客户端地址。服务自己和命令行时为空（写成 null）。
    std::optional<std::string> client;
    Json detail;  // 是 null 时不写这个字段
};

class AuditLog {
public:
    using Clock = std::function<std::chrono::system_clock::time_point()>;

    static constexpr std::uintmax_t kDefaultMaxBytes = std::uintmax_t{10} * 1024 * 1024;

    // data_dir 是 UTF-8 路径，第一次写时建好。clock 为空时用系统时钟。追加一条会让文件超过
    // max_bytes 时，先把现在的文件改名。
    explicit AuditLog(std::string data_dir, std::uintmax_t max_bytes = kDefaultMaxBytes,
                      Clock clock = nullptr);

    // 追加一条。字段顺序：time、user、role、client、action、target、result、detail。
    // 建不了目录、写不了文件时返回 kInternal。可以从多个线程同时调用。
    Status append(const AuditRecord& record);

    // 从新到旧读最多 limit 条；给了 before 就只读时间早于它的。只读当前的 audit.jsonl，读不了的行
    // 跳过。*more 表示还有更早的（满足 before 的）记录。文件不存在时返回空列表。
    Status readRecent(std::size_t limit,
                      const std::optional<std::chrono::system_clock::time_point>& before,
                      std::vector<Json>* entries, bool* more) const;

    // audit.jsonl 的完整路径（UTF-8）。
    std::string path() const;

private:
    std::string data_dir_;
    std::uintmax_t max_bytes_;
    Clock clock_;
    mutable std::mutex mutex_;
};

}  // namespace station
}  // namespace oi
