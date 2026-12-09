// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli live 的异步控制台打印器：后台线程按 FIFO 顺序输出，避免控制台阻塞拖慢工位线程。
// 写函数由调用方传入，只用标准 C++，便于在 dev 预设下做单元测试。
#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace oi {
namespace cli {

// 异步打印器：多工位线程与存图线程调用 printLine() 非阻塞入队，队列满时丢弃并计数；
// 主线程调用 printBlock() 写入统计块或提示信息，不丢弃且与普通行共用同一 FIFO 队列保持先后顺序。
// 停止时（stop() 或析构）会把队列中剩余内容全部写完再退出后台线程。
class LivePrinter {
public:
    using WriteFn = std::function<void(bool to_stderr, const std::string& text)>;

    static constexpr std::size_t kDefaultMaxQueueLines = 1000;

    // 构造时启动后台打印线程。writer 为空时打印调用直接忽略且不启动线程；
    // max_queue_lines 为 0 时按 kDefaultMaxQueueLines 处理。
    explicit LivePrinter(WriteFn writer, std::size_t max_queue_lines = kDefaultMaxQueueLines);
    ~LivePrinter();

    LivePrinter(const LivePrinter&) = delete;
    LivePrinter& operator=(const LivePrinter&) = delete;

    // 非阻塞入队一行（自动附加 '\n'）。队列达到上限或已停止时丢弃该行并计数。
    void printLine(const std::string& line, bool to_stderr = false);

    // 入队重要文本块（原样写入，不丢弃，允许超过队列上限），与普通行共享同一 FIFO 队列。
    void printBlock(const std::string& text, bool to_stderr = false);

    // 取出并清零区间内丢弃的普通行数（线程安全）。
    std::uint64_t takeIntervalDropped();

    // 读取全程丢弃的普通行数（线程安全）。
    std::uint64_t totalDropped() const;

    // 停止接收新输出，把队列中剩余条目全部写完后等待后台线程退出；可安全重复调用。
    void stop();

private:
    struct Entry {
        bool to_stderr = false;
        std::string text;
    };

    void writerLoop();

    WriteFn writer_;
    std::size_t max_queue_lines_ = kDefaultMaxQueueLines;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Entry> queue_;
    bool stopping_ = false;
    std::uint64_t interval_dropped_ = 0;
    std::uint64_t total_dropped_ = 0;

    std::thread writer_thread_;
};

}  // namespace cli
}  // namespace oi
