// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli live 异步打印器（apps/oi_cli/live_printer.h）的单元测试（只依赖标准 C++）。
// 退出码 = 失败的检查数。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "live_printer.h"

namespace {

std::atomic<int> g_failures{0};

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            g_failures.fetch_add(1, std::memory_order_relaxed);                        \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

struct RecordedWrite {
    bool to_stderr = false;
    std::string text;
};

void testBlockedWriterDropsOverflowKeepsBlocksAndDrainsInOrder() {
    std::mutex gate_mu;
    std::condition_variable gate_cv;
    bool first_entered = false;
    bool allow_finish = false;

    std::mutex out_mu;
    std::vector<RecordedWrite> written;

    // 队列上限设为 4，方便精确检验超出上限的丢弃与统计块不丢。
    oi::cli::LivePrinter printer(
        [&](bool to_stderr, const std::string& text) {
            {
                std::unique_lock<std::mutex> lock(gate_mu);
                if (!first_entered) {
                    first_entered = true;
                    gate_cv.notify_all();
                    gate_cv.wait(lock, [&]() { return allow_finish; });
                }
            }
            std::lock_guard<std::mutex> lock(out_mu);
            written.push_back({to_stderr, text});
        },
        /*max_queue_lines=*/4);

    // 第 1 行被后台线程取出后卡在闸门里。
    printer.printLine("line-0");
    {
        std::unique_lock<std::mutex> lock(gate_mu);
        CHECK(gate_cv.wait_for(lock, std::chrono::seconds(3), [&]() { return first_entered; }));
    }

    // 闸门卡住期间连续写入 10 行（4 行入队，6 行丢弃）以及 2 个统计块（不得丢弃）；
    // 所有调用都必须立刻返回。
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 1; i <= 10; ++i) {
        printer.printLine("line-" + std::to_string(i), /*to_stderr=*/(i % 2 == 0));
    }
    printer.printBlock("stats (interval):\n  block-1\n");
    printer.printLine("line-after-block-1");  // 队列仍满，应继续丢弃
    printer.printBlock("stats (total):\n  block-2\n", /*to_stderr=*/true);
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();

    CHECK(elapsed_ms < 500);
    // 10 行中丢 6 行 + line-after-block-1 丢 1 行 = 共丢 7 行。
    CHECK(printer.totalDropped() == 7);
    CHECK(printer.takeIntervalDropped() == 7);
    CHECK(printer.takeIntervalDropped() == 0);
    CHECK(printer.totalDropped() == 7);

    // 放开闸门并调用 stop()（再重复调用一次确认幂等），剩下的内容必须按 FIFO 顺序全部写完。
    {
        std::lock_guard<std::mutex> lock(gate_mu);
        allow_finish = true;
    }
    gate_cv.notify_all();

    printer.stop();
    printer.stop();

    std::lock_guard<std::mutex> lock(out_mu);
    // 期望写出：line-0（闸门中）+ line-1..4（队列中的 4 行）+ block-1 + block-2 = 共 7 条。
    CHECK(written.size() == 7);
    if (written.size() == 7) {
        CHECK(!written[0].to_stderr && written[0].text == "line-0\n");
        CHECK(!written[1].to_stderr && written[1].text == "line-1\n");
        CHECK(written[2].to_stderr && written[2].text == "line-2\n");
        CHECK(!written[3].to_stderr && written[3].text == "line-3\n");
        CHECK(written[4].to_stderr && written[4].text == "line-4\n");
        CHECK(!written[5].to_stderr && written[5].text == "stats (interval):\n  block-1\n");
        CHECK(written[6].to_stderr && written[6].text == "stats (total):\n  block-2\n");
    }
}

void testConcurrentProducersAndDestructorDrains() {
    std::mutex out_mu;
    std::uint64_t written_count = 0;

    {
        oi::cli::LivePrinter printer(
            [&](bool /*to_stderr*/, const std::string& /*text*/) {
                std::lock_guard<std::mutex> lock(out_mu);
                ++written_count;
            },
            /*max_queue_lines=*/32);

        constexpr int kThreads = 4;
        constexpr int kPerThread = 200;
        std::vector<std::thread> producers;
        for (int t = 0; t < kThreads; ++t) {
            producers.emplace_back([&, t]() {
                for (int i = 0; i < kPerThread; ++i) {
                    printer.printLine("t" + std::to_string(t) + "-" + std::to_string(i));
                }
            });
        }
        for (auto& th : producers) {
            th.join();
        }
        printer.printBlock("final-block\n");
        // 析构前先读取总丢弃数，由析构函数自动调用 stop() 排空队列。
        const std::uint64_t dropped = printer.totalDropped();
        printer.stop();
        std::lock_guard<std::mutex> lock(out_mu);
        // 所有普通行要么被写出要么被计入 dropped，加上 1 个绝不丢弃的 final-block。
        CHECK(written_count + dropped ==
              static_cast<std::uint64_t>(kThreads) * static_cast<std::uint64_t>(kPerThread) + 1);
    }
}

void testDestructorDrainsWithoutExplicitStop() {
    std::mutex out_mu;
    std::vector<std::string> written;
    {
        oi::cli::LivePrinter printer([&](bool /*to_stderr*/, const std::string& text) {
            std::lock_guard<std::mutex> lock(out_mu);
            written.push_back(text);
        });
        printer.printLine("a");
        printer.printLine("b");
        printer.printBlock("c\n");
    }
    CHECK(written.size() == 3);
    if (written.size() == 3) {
        CHECK(written[0] == "a\n");
        CHECK(written[1] == "b\n");
        CHECK(written[2] == "c\n");
    }
}

}  // namespace

int main() {
    testBlockedWriterDropsOverflowKeepsBlocksAndDrainsInOrder();
    testConcurrentProducersAndDestructorDrains();
    testDestructorDrainsWithoutExplicitStop();

    const int failures = g_failures.load(std::memory_order_relaxed);
    if (failures == 0) {
        std::cout << "all oi_cli live_printer tests passed\n";
    }
    return failures;
}
