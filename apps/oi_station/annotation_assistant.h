// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标注助手（docs/api/service-api.md 3.24）：帮忙标注的模型，单独一个进程
// （python -m oi_tools.annotator <任务文件>），大家共用。这里管它的起停、排队、超时和没人用时退出，
// 不管请求是什么意思。线程安全。
//
// 和它说话的格式见 python/oi_tools/annotator.py 的开头：标准输入、输出都是一行一条 JSON，一次只给它
// 一个请求，做完了再给下一个。
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "api_json.h"
#include "oi/status.h"

namespace oi {
namespace station {

struct AssistantStart {
    std::string model;  // 权重的编号，如 "sam2.1-tiny"
    bool can_find = false;
    std::string started_by;
    std::string program;            // Python 的绝对路径
    std::vector<std::string> args;  // 后面再加上任务文件的路径
    std::string weights;            // 权重文件
    std::string dir;                // 任务文件和日志放在这个目录，没有就建
};

struct AssistantOptions {
    std::chrono::milliseconds idle{std::chrono::minutes(10)};    // 这么久没人用就退出
    std::chrono::milliseconds timeout{std::chrono::minutes(2)};  // 一个请求最多等多久
    // 最多几个请求等着（算上正在做的）。每个都占着一个收 HTTP 请求的线程，线程最少有 32 个。
    std::size_t max_waiting = 8;
};

class AnnotationAssistant {
public:
    explicit AnnotationAssistant(AssistantOptions options = {});
    ~AnnotationAssistant();  // 会先 shutdown()

    AnnotationAssistant(const AnnotationAssistant&) = delete;
    AnnotationAssistant& operator=(const AnnotationAssistant&) = delete;

    // 起进程，不等它读完权重。已经开着同一个模型的什么也不做；开着别的先关掉。
    Status start(const AssistantStart& start);
    // 关掉，等进程退出、放掉显存才返回。没开也行。
    void stop();
    // 服务退出：关掉，以后不能再开。
    void shutdown();

    // 3.24 的 assistant 对象。
    Json json() const;
    // 正开着（包括正在读权重）的模型，没开时为空。
    std::string model() const;

    // 让它做一件事，等结果。request 里有 method 和它的参数。出错时 *reason 是接口文档里的 reason：
    // "assistant_off"、"superseded"（kFailedPrecondition），"assistant_busy"（kUnavailable），
    // "bad_image"、"not_supported"（kInvalidArgument）；超时是 kDeadlineExceeded。
    // "prepare" 排在别的后面，后来的顶掉还没轮到的。
    Status ask(Json request, Json* result, std::string* reason);

    // 没人用太久就关掉，不等它退出。隔一会儿调用一次。
    void flush();

private:
    struct Request;
    struct Process;

    void close(Process* process);  // 拿着 mutex_ 调用：不再收请求，结束进程，不等它退出
    void watch(const std::shared_ptr<Process>& process);
    void onLine(Process* process, const std::string& line);
    void sendNext(Process* process);  // 拿着 mutex_ 调用

    const AssistantOptions options_;
    std::mutex start_mutex_;  // 开和关一次只做一个，在 mutex_ 之前拿
    std::thread thread_;      // 等进程退出，拿着 start_mutex_ 才能动
    mutable std::mutex mutex_;
    std::condition_variable answered_;
    std::shared_ptr<Process> process_;  // 没开时为空；正在退出的也还在
    Json error_;                        // 上次没起来、中途退出的原因
    std::chrono::steady_clock::time_point used_;
    bool shut_down_ = false;
};

}  // namespace station
}  // namespace oi
