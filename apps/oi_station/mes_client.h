// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 给 MES 发一条、看它收没收下（docs/io-mes-http.md 的“MES
// 怎么应答”）。推送结果（mes_sender.h）和界面上的 测试消息（3.16）共用，两边判断的规则才一样。
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "api_json.h"
#include "integration_config.h"

namespace httplib {
class ClientImpl;
}

namespace oi {
namespace station {

class MesClient {
public:
    // 收下了；MES 不收这一条；没发成（连不上、超时、别的状态码、应答看不懂），要重发。
    enum class Reply { kAccepted, kRejected, kFailed };

    explicit MesClient(MesConfig config);
    ~MesClient();

    MesClient(const MesClient&) = delete;
    MesClient& operator=(const MesClient&) = delete;

    // 发一条，等应答，最多等 config.timeout。没收下时 *problem 是原因，里面的口令已经遮住。
    // 同一时间只能有一个线程在发。
    Reply post(const Json& message, std::string* problem);
    // 中断正在发的一条，可以从别的线程调用。刚要开始发时中断不了，要隔一会儿再调用。
    void stop();

private:
    Reply judge(int status, const std::string& body, std::string* problem) const;
    std::string excerpt(const std::string& body) const;

    const MesConfig config_;
    std::unique_ptr<httplib::ClientImpl> client_;
    std::shared_ptr<std::string> certificate_problem_;  // 证书没通过检查的原因
    std::string content_type_ = "application/json; charset=utf-8";
    std::vector<std::string> secrets_;  // MES 的应答原样带回来时要遮住的
};

// 界面上点“发测试消息”时发的那一条（3.16）：格式同真的结果，记录编号是 0。
Json mesTestMessage(const std::string& device, const std::string& time);

}  // namespace station
}  // namespace oi
