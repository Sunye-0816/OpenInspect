// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "live_printer.h"

#include <mutex>
#include <string>
#include <utility>

namespace oi {
namespace cli {

LivePrinter::LivePrinter(WriteFn writer, std::size_t max_queue_lines)
    : writer_(std::move(writer)),
      max_queue_lines_(max_queue_lines > 0 ? max_queue_lines : kDefaultMaxQueueLines) {
    if (writer_) {
        writer_thread_ = std::thread([this]() { writerLoop(); });
    }
}

LivePrinter::~LivePrinter() { stop(); }

void LivePrinter::printLine(const std::string& line, bool to_stderr) {
    if (!writer_) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || queue_.size() >= max_queue_lines_) {
            ++interval_dropped_;
            ++total_dropped_;
            return;
        }
        std::string text;
        text.reserve(line.size() + 1);
        text.append(line);
        text.push_back('\n');
        queue_.push_back({to_stderr, std::move(text)});
    }
    cv_.notify_one();
}

void LivePrinter::printBlock(const std::string& text, bool to_stderr) {
    if (!writer_) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) return;
        queue_.push_back({to_stderr, text});
    }
    cv_.notify_one();
}

std::uint64_t LivePrinter::takeIntervalDropped() {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::uint64_t dropped = interval_dropped_;
    interval_dropped_ = 0;
    return dropped;
}

std::uint64_t LivePrinter::totalDropped() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return total_dropped_;
}

void LivePrinter::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    cv_.notify_all();
    if (writer_thread_.joinable()) {
        writer_thread_.join();
    }
}

void LivePrinter::writerLoop() {
    for (;;) {
        Entry entry;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this]() { return stopping_ || !queue_.empty(); });
            if (queue_.empty()) {
                if (stopping_) break;
                continue;
            }
            entry = std::move(queue_.front());
            queue_.pop_front();
        }
        writer_(entry.to_stderr, entry.text);
    }
}

}  // namespace cli
}  // namespace oi
