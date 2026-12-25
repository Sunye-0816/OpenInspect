// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <chrono>
#include <optional>

#include "live_runner.h"

namespace oi::cli {
// 除初始化、销毁外，由工位线程独占。配置和停止标志由 LiveRunner 持有。
class CameraSet {
public:
    CameraSet(const StationConfig& config, const std::atomic<bool>& stop)
        : cfg_(config), stop_(stop) {}
    ~CameraSet() { close(); }
    Status init(const Registry& registry, std::vector<CameraEvent>& waiting);
    using Notify = std::function<void(const CameraEvent&)>;
    bool connect(const Notify& notify);
    void close();
    Status discard();
    Status grab(Frame* frame);
    Status restart();
    std::uint64_t dropped() const { return dropped_; }

private:
    using Clock = std::chrono::steady_clock;
    const StationConfig& cfg_;
    const std::atomic<bool>& stop_;
    std::unique_ptr<ICameraDriver> driver_;
    std::unique_ptr<ICamera> camera_;
    bool ever_connected_ = false;
    bool awaiting_ = false;
    Clock::time_point next_trigger_;
    std::optional<std::uint64_t> previous_;
    std::uint64_t dropped_ = 0;
};
}  // namespace oi::cli
