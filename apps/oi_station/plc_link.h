// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 从 PLC 收拍照信号（任务 034，docs/api/service-api.md 3.16、3.27）：用 Modbus TCP 不停地读 PLC
// 里每个工位的触发号，变了就拍一张，把“拍完了”“做完了”和结果写回去。
// 寄存器和时序见 docs/io-plc-trigger.md。
//
// 读写都在自己的线程里，一条连接管全部工位。工位线程只往队列里放事件，PLC 慢、断线都不拖慢检测。
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "api_json.h"
#include "integration_config.h"
#include "oi/modbus_tcp.h"
#include "run_manager.h"

namespace oi {
namespace station {

// 告诉 PLC 的结果，Modbus TCP 和 OPC UA 一样。
enum class PlcResult : std::uint16_t {
    kNone = 0,   // 没有判定
    kPass = 1,   // OK
    kFail = 2,   // NG
    kError = 3,  // 流程出错
    kNotShot = 4,  // 没拍：没在运行、相机没连上，或者这个工位不是等信号拍照的
    kBusy = 5,     // 没拍：上一件还没做完
    kNoImage = 6,  // 拍了，没收到图
};

PlcResult plcResult(cli::CycleOutcome outcome);
PlcResult plcResult(cli::TriggerMiss miss);

struct PlcLinkOptions {
    PlcConfig config;
    // 给一个工位一次拍照信号（RunManager::trigger）。
    std::function<cli::TriggerReply(const std::string& station, std::uint64_t* trigger_id)> trigger;
    std::function<std::chrono::system_clock::time_point()> clock;  // 空时用系统时钟
};

class PlcLink final : public RunListener {
public:
    static constexpr std::size_t kRegistersPerStation = 4;

    explicit PlcLink(PlcLinkOptions options);
    ~PlcLink() override;  // 会先 stop()

    PlcLink(const PlcLink&) = delete;
    PlcLink& operator=(const PlcLink&) = delete;

    // run_status 是现在的 GET /api/v1/run：以前发生的从它来，以后的从 RunListener 来。
    void start(const Json& run_status);
    // 告诉 PLC 不能触发了，断开。正在等 PLC 应答时最多等到超时。可以重复调用。
    void stop();

    // 3.16 的 plc。
    Json toJson() const;

    void onRunState(RunState state, const std::string& by, const Status* error,
                    std::chrono::system_clock::time_point time) override;
    void onCycle(const cli::CycleResult& result,
                 std::chrono::system_clock::time_point time) override;
    void onCamera(const cli::CameraEvent& event, const std::string& station_state,
                  std::chrono::system_clock::time_point time) override;
    void onTrigger(const cli::TriggerEvent& event,
                   std::chrono::system_clock::time_point time) override;

private:
    // 一个工位写给 PLC 的寄存器，按地址的顺序。
    struct Registers {
        std::uint16_t ready = 0;
        std::uint16_t captured = 0;
        std::uint16_t result = 0;
        std::uint16_t done = 0;
    };
    struct Channel {
        std::string station;
        std::optional<std::uint16_t> number;  // 上次读到的触发号，还没读到过时为空
        std::uint64_t trigger_id = 0;  // 这个触发号拍的是哪个信号，0 表示没在拍
        bool can_shoot = false;        // 工位能不能收信号
        Registers now;                 // 应该写给 PLC 的
        std::optional<Registers> written;  // PLC 里现在的，不知道时为空
        std::string time;                  // 最近一次读到新触发号的时间
    };
    struct Event {
        enum class Kind { kRunning, kStopped, kReady, kNotReady, kCaptured, kDone };
        Kind kind = Kind::kRunning;
        std::string station;
        std::uint64_t trigger_id = 0;
        PlcResult result = PlcResult::kNone;
    };

    void push(Event event);
    void loop();
    // 处理队列里的事件，把状态复制一份给 toJson()。
    void handleEvents();
    // 连上，看看 PLC 里现在是什么，把状态写过去。
    Status connect();
    // 读一次触发号，变了的拍一张。
    Status poll();
    void shoot(Channel& channel, std::uint16_t number);
    // 把变了的写给 PLC，“做完的触发号”最后写。
    Status flush();
    // 心跳加一，整块重写一遍：PLC 断过电、清过寄存器也能恢复。
    Status beat();
    // 等到 deadline、有事件或者要停了。要停时返回 false。
    bool waitUntil(std::chrono::steady_clock::time_point deadline);
    void setError(const std::string& error);
    std::uint16_t statusAddress(std::size_t channel) const;

    const PlcLinkOptions options_;
    // 下面几个只在自己的线程里用（start() 之前除外）。
    ModbusClient client_;
    std::vector<Channel> channels_;
    bool running_ = false;
    std::uint16_t heartbeat_ = 0;
    bool synced_ = false;  // 连上过，读过 PLC 里原来的状态

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    bool stopping_ = false;
    std::vector<Event> events_;
    std::vector<Channel> snapshot_;  // 给 toJson()
    bool connected_ = false;
    std::string error_;
    std::thread thread_;
};

}  // namespace station
}  // namespace oi
