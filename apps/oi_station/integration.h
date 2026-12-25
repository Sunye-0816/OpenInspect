// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 对接（docs/api/service-api.md 3.16）：按 integration.json 开关 OPC UA 服务器、MES 推送和从 PLC 收
// 拍照信号，运行中也能换设置。运行中的事、写好的记录都先到这里，再转给开着的那几样；换的时候工位
// 线程不用等。
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "api_json.h"
#include "integration_config.h"
#include "mes_client.h"
#include "mes_sender.h"
#include "opcua_security.h"
#include "opcua_server.h"
#include "plc_link.h"
#include "run_manager.h"
#include "users_file.h"

namespace oi {
namespace station {

struct IntegrationOptions {
    std::string data_dir;  // UTF-8 路径，空表示没有，什么都不开
    std::string version;   // OpenInspect 的版本
    // GET /api/v1/run 的正文。
    std::function<Json()> run_status;
    // OPC UA 的登录，见 OpcUaServerOptions。
    std::function<bool(const std::string& user, const std::string& password, UserAccount* account)>
        login;
    std::function<std::optional<Role>(const UserAccount& account)> current_role;
    // 工位下一件的工件编号（3.15）。
    std::function<PartIds&()> part_ids;
    // 给一个工位一次拍照信号（3.27）。
    std::function<cli::TriggerReply(const std::string& station, std::uint64_t* trigger_id)> trigger;
    std::function<std::chrono::system_clock::time_point()> clock;  // 空时用系统时钟
};

// 可以从任意线程同时调用。上面的函数在 OPC UA 的线程和调用 apply() 的线程里调用。
class Integration final : public RunListener {
public:
    explicit Integration(IntegrationOptions options);
    ~Integration() override;  // 会先 stop()

    Integration(const Integration&) = delete;
    Integration& operator=(const Integration&) = delete;

    // 服务启动时：读配置文件，按它打开。文件写错了只是不开，原因在 toJson() 里。
    void start();
    // 换成新的设置：只重启改到的，重启完才返回。
    void apply(const IntegrationConfig& next);
    // 都关掉。MES 没发完的下次启动接着发。可以重复调用。
    void stop();

    // 按 mes 真的发一条测试消息，等到有结果。*result 是 3.16 里返回的正文。别的测试还没结束时返回
    // false，什么都没发。
    bool testMes(const MesConfig& mes, const std::string& device, Json* result);
    // 中断正在等的测试，以后的也不再发：服务要退出了，不等 MES 超时。
    void stopTests();

    // OPC UA 的证书和信任的客户端（3.16）。
    OpcUaSecurity& opcuaSecurity() { return opcua_security_; }
    // 按现在的设置重新打开 OPC UA 服务器，客户端都断开：换了证书、去掉了信任的客户端以后要这样。
    void restartOpcUa();

    // 运行记录库里有新记录了。
    void recordsWritten();

    // GET /api/v1/integration 的正文。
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
    void openOpcUa(const IntegrationConfig& config);
    void restartMes(const IntegrationConfig& config);
    void restartPlc(const IntegrationConfig& config);
    std::shared_ptr<OpcUaServer> opcua() const;
    std::shared_ptr<MesSender> mes() const;
    std::shared_ptr<PlcLink> plc() const;

    const IntegrationOptions options_;
    OpcUaSecurity opcua_security_;
    std::mutex apply_mutex_;    // 一次只换一份设置，也保护 config_
    IntegrationConfig config_;  // 正在用的

    // 只在取、换指针的时候拿着：拿着它时不调用别的东西，RunManager 会拿着自己的锁进来。
    mutable std::mutex mutex_;
    std::string error_;
    std::shared_ptr<OpcUaServer> opcua_;
    std::shared_ptr<MesSender> mes_;
    std::shared_ptr<PlcLink> plc_;
    std::shared_ptr<MesClient> testing_;  // 正在发测试消息的
    bool tests_stopped_ = false;
};

}  // namespace station
}  // namespace oi
