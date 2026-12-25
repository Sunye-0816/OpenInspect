// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <chrono>
#include <deque>
#include <mutex>

#include "live_runner.h"

namespace fake {
using Clock = std::chrono::steady_clock;
std::int64_t nowNs();
struct Sensor {
    struct Shot {
        int part;
        std::int64_t ns;
        Clock::time_point due;
    };
    std::mutex mutex;
    std::deque<Shot> queue;
    std::atomic<bool> offline{false}, fail_start{false}, fail_stop{false}, fail_feature{false},
        software{false};
    std::atomic<int> opens{0}, starts{0}, shots{0}, delay_ms{0}, reads{0};
    void send(int part, std::int64_t ns, int delay = 0);
};
struct Bank {
    explicit Bank(int count);
    Sensor camera[8];
    oi::StationConfig cfg;
    oi::Registry registry;
};
int number(const oi::Image& img, int index);
}  // namespace fake
