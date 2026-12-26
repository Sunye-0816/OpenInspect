// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一个跑 Python 脚本的进程，一问一答（任务 045）。
// 消息的写法见 python/openinspect/worker.py 的开头。
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "child_process.h"
#include "oi/status.h"
#include "value_json.h"

namespace oi {
namespace python {

// 用哪个 Python。路径都是绝对路径，UTF-8。
struct Runtime {
    std::string python;  // 解释器
    std::string worker;  // openinspect/worker.py
    // 另外装的包的目录（packages.h），没有时为空。有人拿着的不会被删。
    std::shared_ptr<const std::string> packages;
};

// 脚本出的错。
struct ScriptProblem {
    std::string message;    // 一句话
    int line = 0;           // 脚本的第几行，不知道时是 0
    std::string traceback;  // Python 的完整报错

    // 例如 “line 12: ValueError: bad part”。
    std::string text() const;
};

class PythonProcess {
public:
    using Clock = std::chrono::steady_clock;

    // 起进程，不等它准备好。work_dir 必须已经在；log_path 是它打印的东西写到哪。
    static Status start(const Runtime& runtime, const std::string& work_dir,
                        const std::string& log_path, std::unique_ptr<PythonProcess>* out);

    // 关掉它的输入让它自己收尾，一秒还没退出就结束它。
    ~PythonProcess();
    PythonProcess(const PythonProcess&) = delete;
    PythonProcess& operator=(const PythonProcess&) = delete;

    // 问一句，不等回答，对方不读也不会卡在这里。上一句答了才能问下一句。
    void send(Json message);
    // 接着答对方要的（worker.py 的 need），id 和刚才问的一样。
    void answer(Json message);

    // 等回答。*reply 里可能是 error。时间到了返回 kDeadlineExceeded，可以接着等。
    // 进程没了返回 kUnavailable，说明里有退出码。
    Status wait(Clock::time_point deadline, Json* reply);

    // run 太久没做完时它说停在哪一行。还没说的话最多等到 deadline，等不到是空的。
    std::optional<ScriptProblem> slow(Clock::time_point deadline);

    void kill();

private:
    PythonProcess() = default;
    void onLine(const std::string& line);
    void write(Json message);

    std::mutex mutex_;  // 下面到 slow_
    std::condition_variable changed_;
    std::int64_t id_ = 0;
    std::optional<Json> reply_;
    bool ended_ = false;
    std::string wrong_;  // 说的话不对：版本对不上
    std::optional<ScriptProblem> slow_;

    std::thread writer_;  // 长的消息在这里写
    std::atomic<bool> writing_{false};
    // 放在最后：它析构完，读输出的线程就没了，上面的才能析构。
    std::unique_ptr<ChildProcess> child_;
};

// 回答里的 error，没有时返回空的。
std::optional<ScriptProblem> problemOf(const Json& reply);

}  // namespace python
}  // namespace oi
