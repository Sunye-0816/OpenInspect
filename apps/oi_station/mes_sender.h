// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 把每件结果推给 MES（docs/io-mes-http.md，任务 029）：自己的线程按编号从运行记录库里一条条读，
// HTTP POST 出去，收下一条才发下一条。发到哪一条记在库里，断线、重启都从断的地方接着发，所以
// 工位线程不用等 MES，也不会因为 MES 停机丢件。至少发一次，可能重复。
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "api_json.h"
#include "integration_config.h"

namespace httplib {
class Client;
}

namespace oi {
namespace station {

struct MesSenderOptions {
    MesConfig config;
    std::string device;
    std::string database;  // 运行记录库的 UTF-8 路径
    std::function<std::chrono::system_clock::time_point()> clock;  // 空时用系统时钟
    // 没发成时隔多久重发：从 first_retry 开始每次加倍，最多 max_retry。只有测试会改。
    std::chrono::milliseconds first_retry{1000};
    std::chrono::milliseconds max_retry{60000};
};

// 发给 MES 的一条消息。record 是带流程输出的运行记录（3.13）。
Json mesMessage(const std::string& device, const Json& record);

class MesSender {
public:
    explicit MesSender(MesSenderOptions options);
    ~MesSender();  // 会先 stop()

    MesSender(const MesSender&) = delete;
    MesSender& operator=(const MesSender&) = delete;

    void start();
    // 中断正在发的一条（下次启动会重发），等线程退出。可以重复调用。
    void stop();
    // 运行记录库里有新记录了。可以从任意线程调用，不会等。
    void wake();

    // 3.16 的 mes。
    Json toJson() const;

private:
    enum class State { kIdle, kSending, kRetrying, kUnavailable };
    enum class Reply { kAccepted, kRejected, kRetry };

    void loop();
    // 一直发到没有新记录、没发成或者要停了。*progress：MES 至少回应了一条（收下或拒收）。
    State drain(bool* progress);
    Reply post(const Json& message, std::string* problem);
    Reply judge(int status, const std::string& body, std::string* problem) const;
    std::string excerpt(const std::string& body) const;
    // 记下最近的错误。和上次一样的不再写日志，免得 MES 停机一晚写满日志。
    void setError(std::int64_t record, const std::string& message, bool always_log);
    std::chrono::system_clock::time_point now() const;
    bool stopping() const;

    const MesSenderOptions options_;
    const std::chrono::system_clock::time_point created_;
    std::unique_ptr<httplib::Client> client_;
    std::string content_type_ = "application/json; charset=utf-8";
    std::vector<std::string> secrets_;  // MES 的应答原样带回来时要遮住的
    std::int64_t unsaved_ = 0;  // MES 回应过、还没能记进库里的编号，只在发送线程里用

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    bool stopping_ = false;
    bool woken_ = false;
    bool finished_ = true;
    State state_ = State::kIdle;
    std::int64_t position_ = -1;  // 处理到哪一条，-1 表示还没打开过库
    std::int64_t sent_ = 0;
    std::int64_t rejected_ = 0;
    std::string last_sent_at_;
    std::string logged_;  // 上次写进日志的错误，发成功以后清空
    Json last_error_;     // {"time", "record", "message"} 或 null
    std::thread thread_;
};

}  // namespace station
}  // namespace oi
