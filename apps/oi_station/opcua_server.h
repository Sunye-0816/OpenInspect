// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// OPC UA 服务器（节点和用法见 docs/io-opcua.md，任务 029）：把每个工位的状态和最近一件的结果给
// PLC、SCADA 读，PLC 可以写下一件的工件编号，也可以给拍照信号（任务 034）。
// OPC UA 库只在自己的线程里用；运行中的事放进队列，工位线程不等它。
// 一件的全部变量在一次回调里换完，所以一次读请求读到的一定是同一件。
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "api_json.h"
#include "integration_config.h"
#include "opcua_security.h"
#include "run_manager.h"
#include "users_file.h"

namespace oi {
namespace station {

struct OpcUaServerOptions {
    OpcUaConfig config;
    std::string device;
    std::string version;  // OpenInspect 的版本
    // 工位 ID，同 GET /api/v1/run 的 stations。
    std::function<std::vector<std::string>()> stations;
    // 核对名字和密码，成功时给出这个账号。
    std::function<bool(const std::string& user, const std::string& password, UserAccount* account)>
        login;
    // 登录时给出的账号现在的角色，每次读写都问。账号删了、改了密码时为空，这个客户端的会话关掉，
    // 要重新登录。
    std::function<std::optional<Role>(const UserAccount& account)> current_role;
    // 下一件的工件编号（3.15）。写之前已经检查过合不合法，空表示清掉。
    std::function<std::string(const std::string& station)> next_part_id;
    std::function<void(const std::string& station, const std::string& part_id)> set_part_id;
    // 给一个拍照信号，同 RunManager::trigger。
    std::function<cli::TriggerReply(const std::string& station, std::uint64_t* trigger_id)> trigger;
    // 证书和信任的客户端。config.security 不是 kNone 时要有，要比服务器活得久。
    OpcUaSecurity* security = nullptr;
    // 没启动起来（端口被占用、网卡还没好）时隔多久再试。只有测试会改。
    std::chrono::milliseconds retry{5000};
};

// 上面的函数都在 OPC UA 的线程里调用。
class OpcUaServer final : public RunListener {
public:
    explicit OpcUaServer(OpcUaServerOptions options);
    ~OpcUaServer() override;  // 会先 stop()

    OpcUaServer(const OpcUaServer&) = delete;
    OpcUaServer& operator=(const OpcUaServer&) = delete;

    // 启动线程。端口被占用这类错误不在这里报，看 toJson() 的 error，会一直重试。
    // run 是现在的运行状态（GET /api/v1/run 的正文），运行中打开时工位的状态和计数从它接着；可以为
    // null。要在接上运行中的事以后再取，中间漏不掉，也不会数两遍。
    void start(const Json& run = nullptr);
    // 断开客户端，等线程退出。可以重复调用。
    void stop();

    // 3.16 的 opcua。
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
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace station
}  // namespace oi
