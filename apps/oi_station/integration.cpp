// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "integration.h"

#include <filesystem>
#include <thread>
#include <utility>
#include <vector>

#include "station_log.h"
#include "time_text.h"

namespace oi {
namespace station {

Integration::Integration(IntegrationOptions options)
    : options_(std::move(options)), opcua_security_(options_.data_dir, options_.clock) {}

Integration::~Integration() { stop(); }

void Integration::start() {
    if (options_.data_dir.empty()) return;
    IntegrationConfig config;
    const Status st = loadIntegrationConfig(options_.data_dir, &config);
    if (st.ok()) {
        apply(config);
        return;
    }
    logError("[integration] not started: " + st.message());
    std::lock_guard<std::mutex> lock(mutex_);
    error_ = st.message();
}

void Integration::apply(const IntegrationConfig& next) {
    std::lock_guard<std::mutex> applying(apply_mutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        error_.clear();
    }
    const bool renamed = next.device != config_.device;
    if (renamed || next.opcua != config_.opcua) openOpcUa(next);
    if (renamed || next.mes != config_.mes) restartMes(next);
    if (next.plc != config_.plc) restartPlc(next);
    config_ = next;
}

void Integration::stop() { apply(IntegrationConfig()); }

void Integration::restartOpcUa() {
    std::lock_guard<std::mutex> applying(apply_mutex_);
    if (config_.opcua) openOpcUa(config_);
}

void Integration::openOpcUa(const IntegrationConfig& config) {
    std::shared_ptr<OpcUaServer> old;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        old = std::move(opcua_);
        opcua_.reset();
    }
    // 先停旧的：端口可能一样，OPC UA 库也只能有一个线程在用。
    if (old) {
        old->stop();
        if (!config.opcua) logInfo("[opcua] stopped");
    }
    if (!config.opcua) return;
    OpcUaServerOptions o;
    o.config = *config.opcua;
    o.device = config.device;
    o.version = options_.version;
    o.stations = [this] {
        std::vector<std::string> ids;
        const Json run = options_.run_status();
        for (const auto& item : run.at("stations")) ids.push_back(item.at("id").get<std::string>());
        return ids;
    };
    o.login = options_.login;
    o.current_role = options_.current_role;
    o.next_part_id = [this](const std::string& station) {
        return options_.part_ids().next(station);
    };
    o.set_part_id = [this](const std::string& station, const std::string& part_id) {
        options_.part_ids().set(station, part_id);
    };
    o.trigger = options_.trigger;
    o.security = &opcua_security_;
    auto server = std::make_shared<OpcUaServer>(std::move(o));
    {
        std::lock_guard<std::mutex> lock(mutex_);
        opcua_ = server;
    }
    // 先接上运行中的事，再取现在的状态：中间发生的都在队列里，不会漏。
    server->start(options_.run_status());
}

void Integration::restartMes(const IntegrationConfig& config) {
    std::shared_ptr<MesSender> old;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        old = std::move(mes_);
        mes_.reset();
    }
    // 先停旧的：发到哪一条记在库里，两个一起发会重复。
    if (old) {
        old->stop();
        if (!config.mes) logInfo("[mes] stopped");
    }
    if (!config.mes) return;
    MesSenderOptions o;
    o.config = *config.mes;
    o.device = config.device;
    o.database = (std::filesystem::u8path(options_.data_dir) / "records" / "records.db").u8string();
    o.clock = options_.clock;
    auto sender = std::make_shared<MesSender>(std::move(o));
    {
        std::lock_guard<std::mutex> lock(mutex_);
        mes_ = sender;
    }
    sender->start();
    logInfo("[mes] sending results to " + config.mes->display_url);
}

void Integration::restartPlc(const IntegrationConfig& config) {
    std::shared_ptr<PlcLink> old;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        old = std::move(plc_);
        plc_.reset();
    }
    // 先停旧的：两个一起读，一个触发号会拍两次。
    if (old) {
        old->stop();
        if (!config.plc) logInfo("[plc] stopped");
    }
    if (!config.plc) return;
    PlcLinkOptions o;
    o.config = *config.plc;
    o.trigger = options_.trigger;
    o.clock = options_.clock;
    auto link = std::make_shared<PlcLink>(std::move(o));
    {
        std::lock_guard<std::mutex> lock(mutex_);
        plc_ = link;
    }
    // 同 OPC UA：先接上运行中的事，再取现在的状态。
    link->start(options_.run_status());
}

bool Integration::testMes(const MesConfig& mes, const std::string& device, Json* result) {
    const auto client = std::make_shared<MesClient>(mes);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (testing_ || tests_stopped_) return false;
        testing_ = client;
    }
    const auto now = options_.clock ? options_.clock() : std::chrono::system_clock::now();
    const auto begin = std::chrono::steady_clock::now();
    std::string problem;
    const MesClient::Reply reply =
        client->post(mesTestMessage(device, formatLocalTime(now)), &problem);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - begin);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        testing_.reset();
    }
    Json j;
    j["outcome"] = reply == MesClient::Reply::kAccepted   ? "accepted"
                   : reply == MesClient::Reply::kRejected ? "rejected"
                                                          : "failed";
    j["elapsed_ms"] = elapsed.count();
    j["message"] = reply == MesClient::Reply::kAccepted ? Json(nullptr) : Json(problem);
    *result = std::move(j);
    return true;
}

void Integration::stopTests() {
    while (true) {
        std::shared_ptr<MesClient> client;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            tests_stopped_ = true;
            client = testing_;
        }
        if (!client) return;
        client->stop();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

std::shared_ptr<OpcUaServer> Integration::opcua() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return opcua_;
}

std::shared_ptr<MesSender> Integration::mes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return mes_;
}

std::shared_ptr<PlcLink> Integration::plc() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return plc_;
}

void Integration::recordsWritten() {
    if (const auto sender = mes()) sender->wake();
}

Json Integration::toJson() const {
    std::string error;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        error = error_;
    }
    const auto server = opcua();
    const auto sender = mes();
    const auto link = plc();
    Json j;
    j["config_error"] = error.empty() ? Json(nullptr) : Json(error);
    j["opcua"] = server ? server->toJson() : Json(nullptr);
    j["mes"] = sender ? sender->toJson() : Json(nullptr);
    j["plc"] = link ? link->toJson() : Json(nullptr);
    return j;
}

void Integration::onRunState(RunState state, const std::string& by, const Status* error,
                             std::chrono::system_clock::time_point time) {
    if (const auto server = opcua()) server->onRunState(state, by, error, time);
    if (const auto link = plc()) link->onRunState(state, by, error, time);
}

void Integration::onCycle(const cli::CycleResult& result,
                          std::chrono::system_clock::time_point time) {
    // PLC 等着结果，先给它。
    if (const auto link = plc()) link->onCycle(result, time);
    if (const auto server = opcua()) server->onCycle(result, time);
}

void Integration::onCamera(const cli::CameraEvent& event, const std::string& station_state,
                           std::chrono::system_clock::time_point time) {
    if (const auto server = opcua()) server->onCamera(event, station_state, time);
}

void Integration::onTrigger(const cli::TriggerEvent& event,
                            std::chrono::system_clock::time_point time) {
    if (const auto link = plc()) link->onTrigger(event, time);
    if (const auto server = opcua()) server->onTrigger(event, time);
}

}  // namespace station
}  // namespace oi
