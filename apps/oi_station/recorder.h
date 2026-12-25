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
#include <set>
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
    std::function<void()> after_write;  // 写完一批，在写线程里调用，不能慢，不能抛异常
};

struct RecordFilter {
    std::set<std::string> stations, outcomes;
    std::string part_id;  // 空表示不限
    std::int64_t from = INT64_MIN, to = INT64_MAX, before = 0, limit = 100;
};

struct ReplayInput {
    std::int64_t id;
    std::string station, outcome, path;
    Json image;
    // 多相机有存图时按配置顺序给出文件及尺寸，单图和未存图时为空。
    cli::SavedPart files{};
    Json images = nullptr;
};

class RecordStore {
public:
    void ensureOpen(const std::string& dir);
    bool available() const { return ready_; }
    // 独立只读连接。查图时单独给出内部路径，不取流程输出。
    static std::vector<ReplayInput> selectReplay(const std::filesystem::path& path,
                                                 const RecordFilter& filter,
                                                 const std::set<std::int64_t>& ids);
    static Json list(const std::filesystem::path& path, const RecordFilter& filter);
    static Json find(const std::filesystem::path& path, std::int64_t id,
                     std::string* file = nullptr, cli::SavedPart* files = nullptr);
    // 最大的记录编号，没有记录时为 0。
    static std::int64_t lastId(const std::filesystem::path& path);

private:
    friend class Recorder;
    std::shared_ptr<sqlite3> db_;
    std::atomic<bool> ready_{false};
};

// 按编号从小到大读记录，在库里记住处理到哪一条（推给 MES 用）。位置和记录在同一个库里，坏库换成
// 新的以后不会错位。自己开一个连接，出错时抛异常。
class RecordCursor {
public:
    // 库里还没有这个名字的位置时，从 since 以后的第一条开始，更早的不管。
    RecordCursor(const std::filesystem::path& path, std::string name,
                 std::chrono::system_clock::time_point since);
    std::int64_t position() const { return position_; }
    std::int64_t lastId();
    // position() 后面的第一条（带流程输出），没有时返回 false。摘要或输出坏了时 *record 为 null。
    bool next(std::int64_t* id, Json* record);
    // 记下处理到 id 了。
    void advance(std::int64_t id);

private:
    std::shared_ptr<sqlite3> db_;
    std::string name_;
    std::int64_t position_ = 0;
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
                 const std::string& path = {}, std::uintmax_t bytes = 0,
                 const cli::SavedPart& files = {});
    std::vector<cli::SaveCounts> counts(bool interval);

private:
    struct Job {
        std::size_t index;
        Time time;
        cli::CycleResult cycle;
        std::string path;
        std::uintmax_t bytes;
        cli::SavedPart files;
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
