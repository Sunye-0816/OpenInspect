// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检测服务 oi_station 的 HTTP 接口（docs/api/service-api.md）。现在提供服务信息、注册表和相机列表，
// 只给本机用：还没有登录，来的请求都按 viewer 处理。
#pragma once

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
};

class StationServer {
public:
    // registry 要比服务活得久，服务只读它。
    StationServer(const Registry& registry, StationServerOptions options);
    ~StationServer();  // 会先 stop()

    StationServer(const StationServer&) = delete;
    StationServer& operator=(const StationServer&) = delete;

    // 在 address:port 上监听，port 为 0 时由系统分配。成功返回时已经能接受连接，请求在后台线程里
    // 处理。端口被占用、地址不对返回 kUnavailable；只能成功调用一次。
    Status start(const std::string& address, int port);

    // 实际监听的端口，start() 成功以后才有意义。
    int port() const;

    // 不再接受新连接，等后台线程退出。可以重复调用。
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace station
}  // namespace oi
