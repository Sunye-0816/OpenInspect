// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 训练任务（docs/api/service-api.md 3.22）怎么跑、怎么存。一个任务起一个训练程序
// （python -m oi_tools.worker <任务文件>），同一时间只跑一个。这里不管任务是做什么的：参数由调用者
// 查好，做出来的东西由调用者给的函数收走。
//
// 训练目录的 jobs/ 里一个任务一个子目录，名字是任务编号：
//   job.json       任务对象，状态变了才写
//   worker.json    给训练程序的任务文件
//   history.jsonl  每轮的结果，一行一条
//   log.txt        训练程序的标准错误
//   out/           训练程序写结果的地方，任务结束就删掉；做完了却收不走时留着
//
// 训练程序在标准输出上一行一条 JSON（不认识的跳过，别的库可能也往标准输出写东西）：
//   {"type": "progress", "stage": "train", "fraction": 0.37, "epoch": 37, ...}
//   {"type": "history", "epoch": 37, "loss": 3.8, "val_ap50": 0.88}
//   {"type": "result", "result": {...}}
//   {"type": "error", "code": "Internal", "reason": "out_of_memory", "message": "..."}
// 做完要有 result 而且退出码是 0；没说原因就退出的算 crashed。标准输入收到一行 stop 时提前结束。
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "api_json.h"
#include "oi/status.h"

namespace oi {
namespace station {

class ChildProcess;

struct JobStart {
    std::string program;            // 训练程序的绝对路径，一般是 Python
    std::vector<std::string> args;  // 后面再加上任务文件的路径
    std::vector<std::pair<std::string, std::string>> env;  // 要改的环境变量
    Json request;  // 任务对象里的 request，要有 kind
    Json worker;   // 写进任务文件的，另外会加上 format、version、kind 和 out
    std::string started_by;
    bool low_priority = false;  // 检测还在运行时能跑的（检查数据集、下载）
    // 一句话没说就退出时的错误，空的按 crashed 算。uv 下载 Python 时训练程序还没起来，说不了原因。
    std::string silent_exit_reason, silent_exit_message;
    // 训练程序做完以后，在任务的线程里调用：把 out_dir 里的东西收走，*result 改成给界面看的结果。
    // 出错时任务算失败，*reason 可以写原因。
    std::function<Status(const std::string& out_dir, Json* result, std::string* reason)> publish;
};

struct JobRunnerOptions {
    // 任务开始、结束、有新进度时调用；epoch_result 是新加的一轮，平时为 null。拿着 JobRunner 的锁
    // 调用，好让收到的顺序和变化的顺序一致，所以只能放进队列。
    std::function<void(const Json& job, const Json& epoch_result)> on_change;
    std::function<std::chrono::system_clock::time_point()> clock;  // 空时用系统时钟
    std::chrono::milliseconds progress_interval{1000};             // 进度最多多久推一次
    std::size_t keep_jobs = 100;
};

class JobRunner {
public:
    explicit JobRunner(JobRunnerOptions options);
    ~JobRunner();  // 会先 shutdown()

    JobRunner(const JobRunner&) = delete;
    JobRunner& operator=(const JobRunner&) = delete;

    // 任务存在哪个目录（UTF-8 路径，不用先建好）。上次服务退出时没做完的记成
    // interrupted。有任务在跑 时不换。
    void open(const std::string& dir);

    // 开始一个任务，*job 是任务对象。有任务在跑时返回 kFailedPrecondition，*reason 为
    // "job_running"。 训练程序起不来不在这里报，算任务失败。
    Status start(JobStart start, Json* job, std::string* reason);

    // 正在跑的任务对象，没有时为 null。
    Json current() const;

    // 编号小于 before 的（0 表示从最新的开始），从新到旧最多 limit 个；*more 表示还有更旧的。
    std::vector<Json> list(std::int64_t before, std::size_t limit, bool* more) const;
    // 一个任务。history 不为空时给出每轮的结果。
    bool find(std::int64_t id, Json* job, Json* history) const;
    // 日志的最后几行；*truncated 表示前面还有。
    bool log(std::int64_t id, std::size_t lines, Json* out, bool* truncated) const;

    // 提前结束。不是正在训练检测、分割，或者还没跑完一轮时返回 kFailedPrecondition，*reason 为
    // "cannot_stop"；没有这个任务时返回 kNotFound，*reason 为 "job_not_found"。
    Status stop(std::int64_t id, Json* job, std::string* reason);
    // 取消，等进程都退出了才返回；已经结束的什么也不做。没有这个任务时返回 kNotFound。
    Status cancel(std::int64_t id, bool* cancelled);

    // 推出刚才因为太密没推的进度。隔一会儿调用一次。
    void flush();
    // 服务退出：结束正在跑的，记成 interrupted。以后不能再开始。
    void shutdown();

private:
    struct Running;

    std::chrono::system_clock::time_point now() const;
    void run(const std::shared_ptr<Running>& running, JobStart start);
    void onLine(Running& running, const std::string& line);
    void finish(Running& running, const std::string& state, const Json& error, const Json& result,
                bool keep_out = false);
    void notify(Running& running);  // 拿着 mutex_ 调用

    const JobRunnerOptions options_;
    std::mutex start_mutex_;  // 开始、换目录、退出一次只做一个，在 mutex_ 之前拿
    mutable std::mutex mutex_;
    std::condition_variable finished_;
    std::string dir_;
    std::shared_ptr<Running> running_;  // 正在跑的，没有时为空
    bool shut_down_ = false;
    std::thread thread_;
};

}  // namespace station
}  // namespace oi
