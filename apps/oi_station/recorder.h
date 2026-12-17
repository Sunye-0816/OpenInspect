// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "api_json.h"
#include "live_saver.h"

struct sqlite3;

namespace oi::station {

struct RecordOptions {
    std::size_t capacity = 512;
    std::int64_t image_max_bytes = 0;
    std::function<void(int)> age_scan;   // 测试观察按天清理的全扫描步数
    std::function<void()> before_write;  // 测试时暂停写线程
};

class RecordStore {
public:
    void ensureOpen(const std::string& dir);
    bool available() const { return ready_; }
    // 只读连接，按编号取详情；编号为 0 时从新到旧列摘要。
    static Json read(const std::filesystem::path& path, std::int64_t id = 0,
                     std::int64_t before = 0, int limit = 1000);

private:
    friend class Recorder;
    std::shared_ptr<sqlite3> db_;
    std::atomic<bool> ready_{false};
};

class Recorder {
public:
    using Time = std::chrono::system_clock::time_point;
    Recorder(RecordStore& store, const StationFile& config, RecordOptions options,
             std::function<Time()> clock);
    ~Recorder() { stop(); }
    void stop();
    // 同一队列中先插入检测结果，再关联成功的存图或清除轮转删除的图。
    void enqueue(std::size_t i, const cli::CycleResult& result, Time time,
                 const std::string& path = {}, std::uintmax_t bytes = 0);
    std::vector<cli::SaveCounts> counts(bool interval);

private:
    struct Job {
        std::size_t index;
        Time time;
        cli::CycleResult cycle;
        std::string path;
        std::uintmax_t bytes;
    };
    void loop();
    RecordStore& store_;
    StationFile config_;
    RecordOptions options_;
    std::function<Time()> clock_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool stopping_ = false;
    std::deque<Job> queue_;
    std::vector<cli::SaveCounts> total_, interval_;
    std::thread worker_;
};

}  // namespace oi::station
