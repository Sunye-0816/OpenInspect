// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检测服务 oi_station 的 HTTP 接口（docs/api/service-api.md）。现在提供服务信息、注册表、相机列表、
// 登录和审计日志。本机来的请求不带令牌时按 viewer 处理，别的电脑来的要先登录（第 2 节）。
#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "oi/registry.h"
#include "oi/status.h"

namespace oi {
namespace station {

struct StationServerOptions {
    // 工位文件的路径（UTF-8）。服务信息里的 station_file_name 每次都从磁盘上现在的文件读。
    std::string station_file;
    // Host 头另外允许的主机名，比如工控机的计算机名（3.10）。
    std::vector<std::string> allowed_hosts;
    // 账号文件（UTF-8 路径）。空表示没有账号：登录返回 409，只能监听本机地址。
    std::string users_file;
    // 数据目录（UTF-8 路径），审计日志 audit.jsonl 写在这里。空表示不写审计日志（只用于测试）。
    std::string data_dir;

    // 下面几项只有测试会改。
    std::function<std::chrono::system_clock::time_point()> clock;  // 空时用系统时钟
    std::chrono::seconds token_lifetime{12 * 3600};
    std::function<bool(const std::string& client)> is_local;  // 空时用 isLoopbackAddress
};

class StationServer {
public:
    // registry 要比服务活得久，服务只读它。
    StationServer(const Registry& registry, StationServerOptions options);
    ~StationServer();  // 会先 stop()

    StationServer(const StationServer&) = delete;
    StationServer& operator=(const StationServer&) = delete;

    // 读账号文件，在 address:port 上监听（port 为 0 时由系统分配），写审计日志 service.start。
    // 成功返回时已经能接受连接，请求在后台线程里处理。只能成功调用一次。出错的情况：账号文件
    // 读不了或格式不对（kNotFound、kInvalidArgument）；监听本机以外的地址却没有账号
    // （kFailedPrecondition）；端口被占用、地址不对（kUnavailable）；写不了审计日志（kInternal）。
    Status start(const std::string& address, int port);

    // 实际监听的端口，start() 成功以后才有意义。
    int port() const;

    // 不再接受新连接，等后台线程退出，写审计日志 service.stop。可以重复调用。
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace station
}  // namespace oi
