// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 显卡检查（docs/api/service-api.md 3.25）：在服务自己的进程里一步一步查，做到哪步不行就停在哪步。
// 同一时间只有一个，在单独的线程里跑。最近一次的结果存在数据目录的 acceleration_check.json 里。
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "acceleration.h"
#include "api_json.h"
#include "oi/flow.h"
#include "oi/registry.h"
#include "oi/status.h"
#include "oi/types.h"

namespace oi {
namespace station {

// 开始检查要的东西，请求已经查过。
struct CheckRequest {
    Json request;            // 检查对象里的 request
    std::string user;        // 开始的人
    std::string onnx_path;   // 选的模型；空表示只看显卡能不能用
    std::string task;        // model.json 的 task
    double threshold = 0.5;  // 分数多少算目标
    // 用来比较的图，轮到时才读。空时用服务自己生成的。
    std::vector<std::function<Status(Image*)>> images;
    int runs = 100;
    int minutes = 0;  // 不为 0 时不看 runs，连续跑这么多分钟
    // 做完、失败或取消了，在检查的线程里调用。这时 running() 已经是 false。
    std::function<void(const Json& check)> on_finish;
};

struct AccelerationCheckOptions {
    const Registry* registry = nullptr;
    Acceleration* acceleration = nullptr;
    std::string data_dir;
    std::string service_version;
    std::function<std::chrono::system_clock::time_point()> clock;  // 空时用系统时钟
    // 检查对象变了：换了步骤、做完了，或者离上次有一秒。在检查的线程里调用。
    std::function<void(const Json& check)> on_change;
};

class AccelerationCheck {
public:
    explicit AccelerationCheck(AccelerationCheckOptions options);
    ~AccelerationCheck();  // 会先 cancel()

    // 读上次的结果，服务启动时调用。检查到一半服务就退出了的，算失败。
    void open();
    bool running() const { return running_; }
    // 最近一次检查；没有检查过为 null。
    Json latest() const;
    // 开始。调用方保证没有在运行、试跑、检查，做完以前也不会开始这些。
    Json start(CheckRequest request);
    // 取消正在跑的，等它停下。
    void cancel();

private:
    struct Failure;
    struct Runner;

    void run(CheckRequest request);
    void runSteps(const CheckRequest& request);
    void step(const char* id, const std::function<void()>& work);
    void load(const CheckRequest& request);
    void compare(const CheckRequest& request);
    void speed(const CheckRequest& request);
    void computeStep();
    void update(const std::function<void(Json&)>& change, bool force);
    void progress(double fraction, const Json& remaining_sec);
    void throwIfCancelled() const;
    std::chrono::system_clock::time_point now() const;
    std::string workDir() const;

    const AccelerationCheckOptions options_;
    std::thread thread_;
    std::mutex thread_mutex_;  // 启停线程，在 mutex_ 之前拿
    std::atomic<bool> running_{false};
    std::atomic<bool> cancel_{false};
    mutable std::mutex mutex_;
    Json check_;  // 最近一次
    std::chrono::steady_clock::time_point last_change_{};
    std::unique_ptr<Runner> runner_;  // 只在检查的线程里用
};

// 显示用的系统名字，例如 "Windows 11 (26100)"。
std::string systemName();

}  // namespace station
}  // namespace oi
