// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检测服务的日志文件（任务 025，--log-file）：
// Windows 服务没有控制台，用 --log-file <路径> 把日志写到文件里。每行开头带精确到毫秒的本地时间，
// 超过上限（默认 10 MiB）时改名轮转（oi_station.log -> oi_station.1.log -> ...），最多留 10 个
// 文件，更早的删掉。不带 --log-file 时照旧写标准错误 / 标准输出，不加时间戳。
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <system_error>

#include "oi/status.h"

namespace oi {
namespace station {

// 支持多线程写入、按大小自动轮转的日志文件。路径均为 UTF-8。
class LogFile {
public:
    using Clock = std::function<std::chrono::system_clock::time_point()>;
    using RenameFn =
        std::function<std::error_code(const std::filesystem::path&, const std::filesystem::path&)>;

    static constexpr std::uintmax_t kDefaultMaxBytes = std::uintmax_t{10} * 1024 * 1024;
    static constexpr std::size_t kDefaultMaxFiles = 10;
    static constexpr std::chrono::seconds kRotateRetryInterval{60};

    LogFile(std::string utf8_path, std::uintmax_t max_bytes = kDefaultMaxBytes,
            std::size_t max_files = kDefaultMaxFiles, Clock clock = nullptr);

    // 建好父目录并以追加模式打开日志文件；写不了时返回 kInternal。
    Status open();

    // 写一条日志：多行内容逐行加上 "YYYY-MM-DD HH:MM:SS.mmm " 前缀，超过 max_bytes 前先轮转。
    // 可从多个线程同时调用。
    Status write(const std::string& message);

    // 关闭底层文件流。
    void close();

    // 第 index 个轮转文件路径（0 是当前文件，1 是 .1.ext，以此类推）。
    static std::string rotatedPath(const std::string& utf8_base_path, std::size_t index);

    // 轮转时先把当前文件改名到的临时路径（<base>.rotating）。
    static std::string rotatingPath(const std::string& utf8_base_path);

    // 仅测试用：替换底层改名操作，用于复现“只有当前文件改名失败”以及统计重试次数。
    void setRenameForTest(RenameFn fn);

private:
    Status openStreamLocked();
    std::error_code renamePathLocked(const std::filesystem::path& src,
                                     const std::filesystem::path& dst) const;
    bool shiftHistoryIntoSlotOneLocked(const std::filesystem::path& staging,
                                       std::error_code* out_ec);
    bool rotateLocked(std::chrono::system_clock::time_point now);
    void recordRotateFailureLocked(std::chrono::system_clock::time_point now,
                                   const std::string& what, const std::error_code& ec);
    void clearRotateFailureLocked();

    std::string path_;
    std::uintmax_t max_bytes_;
    std::size_t max_files_;
    Clock clock_;
    RenameFn rename_fn_;
    mutable std::mutex mutex_;
    std::ofstream out_;
    std::uintmax_t current_size_ = 0;
    bool rotate_failing_ = false;
    bool has_rotate_failure_ = false;
    std::chrono::system_clock::time_point last_rotate_failure_{};
};

// 启用全局日志文件（--log-file）；打开失败时保持原样并返回错误。
Status openStationLogFile(const std::string& utf8_path,
                          std::uintmax_t max_bytes = LogFile::kDefaultMaxBytes,
                          std::size_t max_files = LogFile::kDefaultMaxFiles);

// 关闭并停用全局日志文件（恢复写标准错误 / 标准输出）。
void closeStationLogFile();

// 是否已启用日志文件。
bool stationLogToFile();

// 写错误或警告日志：启用 --log-file 时写入带时间戳的日志文件，否则写 std::cerr（不加时间戳）。
void logError(const std::string& message);

// 写启动/停止等运行状态日志：启用 --log-file 时写入带时间戳的日志文件，否则写 std::cout。
void logInfo(const std::string& message);

}  // namespace station
}  // namespace oi
