// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli live 的异步存图模块：所有工位共用一个写盘线程、有界队列防阻塞、按命名规则轮转 max_files。
// 只依赖核心和 oi_cli_live，不直接依赖 OpenCV（实际写盘函数由调用方传入），便于在 dev
// 预设下做单元测试。
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "live_runner.h"
#include "oi/station.h"
#include "oi/status.h"
#include "oi/types.h"

namespace oi {
namespace cli {

// 将单件判定结果转成固定英文标签："PASS"、"FAIL"、"NONE"、"ERROR"。
const char* outcomeLabel(CycleOutcome outcome);

// 判断该判定结果在给定 save_when 策略下是否需要存图。
bool shouldSaveImage(SaveImagesWhen when, CycleOutcome outcome);

// 按任务单 018 约定生成本地时间戳文件名：
// <年月日>_<时分秒>_<毫秒>_<工位ID>_<序号>_<PASS|FAIL|NONE|ERROR>.png
std::string formatLiveImageFileName(std::chrono::system_clock::time_point tp,
                                    const std::string& station_id, std::uint64_t seq,
                                    CycleOutcome outcome, const std::string& input = {});

// 解析并校验一个文件名（不含目录）是否符合 oi_cli live 的存图命名规则；
// 匹配时返回 true，并在 station_id 非空时写出其中的工位 ID；不匹配时清空 *station_id 并返回 false。
// max_files 轮转时只计数、只删除匹配此规则且属于本工位的 .png，不碰别的工位和目录里别的文件。
bool parseLiveSavedImageName(const std::string& filename, std::string* station_id = nullptr,
                             std::string* input = nullptr, std::string* prefix = nullptr);

// 判断一个文件名（不含目录）是否符合 oi_cli live 的存图命名规则。
bool isLiveSavedImageName(const std::string& filename);

// 写成或轮转掉的一张图，单相机时 input 为空，轮转通知里 bytes 为零。
struct SavedImage {
    std::string input, path;
    std::uintmax_t bytes = 0;
};
// 同一件的全部文件，写成时按相机配置顺序排列。
using SavedPart = std::vector<SavedImage>;

struct SaveCounts {
    std::uint64_t saved = 0;    // 实际写盘成功张数
    std::uint64_t dropped = 0;  // 队列满丢弃或写盘失败张数
};

// 异步存图器：多工位线程调用 enqueue() 非阻塞入队，单个后台线程顺序写盘并维护 max_files 上限。
// 停止时（stop() 或析构）会把队列中已入队的图全部写完再退出。
class LiveImageSaver {
public:
    using WriteFn = std::function<Status(const std::string& utf8_path, const Image& image)>;
    using ErrorFn = std::function<void(const std::string& station_id, const std::string& message)>;

    static constexpr std::size_t kDefaultMaxQueueSize = 64;
    static constexpr std::size_t kDefaultMaxQueueBytes = std::size_t{512} * 1024 * 1024;

    // 在 init 前设置。写成后报告序号、路径和字节数，轮转删除后序号为 0。
    std::function<void(std::size_t, std::uint64_t, const SavedPart&)> on_file;

    LiveImageSaver() = default;
    ~LiveImageSaver();

    LiveImageSaver(const LiveImageSaver&) = delete;
    LiveImageSaver& operator=(const LiveImageSaver&) = delete;

    // 启动准备（主线程调用）：为需要存图的工位创建目录、扫描已有匹配文件并启动写盘线程。
    // 若所有工位均为 SaveImagesWhen::kNever，则不创建目录也不启动线程。
    // 队列同时受张数（max_queue_size）和字节数（max_queue_bytes，按 stride * height 计）限制；
    // 空队列总能收下一整件，避免高分辨率相机的图一直存不下来。
    Status init(const StationFile& station_file, WriteFn writer, ErrorFn on_error = {},
                std::size_t max_queue_size = kDefaultMaxQueueSize,
                std::size_t max_queue_bytes = kDefaultMaxQueueBytes);

    // 尝试将单件结果加入写盘队列（工位线程调用，不等待写盘；队列满时丢弃并计数）。
    void enqueue(std::size_t station_index, const CycleResult& result,
                 std::chrono::system_clock::time_point tp = std::chrono::system_clock::now());

    // 返回当前待写完的图片数（队列中的张数 + 正在写盘的那件的张数，线程安全）。
    std::size_t pendingCount() const;

    // 停止接收新图，写完队列中剩余全部图片后等待写盘线程退出。可安全重复调用。
    void stop();

    // 线程安全地取出并清零区间存图计数，以及读取全程存图计数（按工位顺序）。
    std::vector<SaveCounts> takeIntervalCounts();
    std::vector<SaveCounts> totalCounts() const;

private:
    struct StationSaveState {
        std::string station_id;
        SaveImagesWhen when = SaveImagesWhen::kNever;
        std::string dir_utf8;
        int max_files = 0;
        int ok_every = 0;
        std::uint64_t ok_count = 0;
        // 仅由后台写盘线程访问（init() 在启动写盘线程前初始化）。
        std::deque<SavedPart> tracked_files;
        std::size_t tracked_count = 0;
    };

    struct SaveJob {
        std::size_t station_index = 0;
        std::uint64_t seq = 0;
        SavedPart files;
        std::vector<Image> images;
        std::size_t bytes = 0;
    };

    void writerLoop();

    WriteFn writer_;
    ErrorFn on_error_;
    std::size_t max_queue_size_ = kDefaultMaxQueueSize;
    std::size_t max_queue_bytes_ = kDefaultMaxQueueBytes;
    std::vector<StationSaveState> stations_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<SaveJob> queue_;
    std::size_t queued_bytes_ = 0;
    std::size_t in_flight_ = 0, queued_count_ = 0;
    bool stopping_ = false;
    std::vector<SaveCounts> interval_counts_;
    std::vector<SaveCounts> total_counts_;

    std::thread writer_thread_;
};

}  // namespace cli
}  // namespace oi
