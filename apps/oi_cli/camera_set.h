// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <chrono>
#include <optional>

#include "live_runner.h"

namespace oi::cli {
struct PartImage {
    std::string input;
    Frame frame;
    double offset_ms;
};
struct Part {
    std::vector<PartImage> images;
    std::vector<std::string> missing;
    std::int64_t earliest_ns = 0;
    double spread_ms = 0;
};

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
    bool take(Part& part, const Notify& notify);
    bool drain(const Notify& notify);
    void restartAll(const Notify& notify);
    const auto& pairing() const { return pairing_; }
    Status discard();
    Status grab(Frame* frame);
    Status restart();
    std::uint64_t dropped() const { return dropped_; }

private:
    using Clock = std::chrono::steady_clock;
    const StationConfig& cfg_;
    const std::atomic<bool>& stop_;
    struct Channel {
        const StationCamera* cfg;
        std::string input, name;
        std::unique_ptr<ICameraDriver> driver;
        std::unique_ptr<ICamera> camera;
        Clock::time_point retry;
        bool started = false, ever = false;
        std::optional<Frame> head;
        std::int64_t last_ns = 0;
        std::optional<std::uint64_t> previous;
    };
    std::vector<Channel> channels_;
    std::optional<PairingStats> pairing_;
    void lost(Channel& ch, const Status& reason, const Notify& notify, bool retry = false);
    Status prepare(Channel& ch);
    bool collect(Part& part, const Notify& notify, Clock::time_point deadline);
    bool awaiting_ = false;
    Clock::time_point next_trigger_;
    std::uint64_t dropped_ = 0;
};
}  // namespace oi::cli
