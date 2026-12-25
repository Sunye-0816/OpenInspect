// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检测服务 oi_station 的 HTTP 接口（docs/api/service-api.md）：服务信息、注册表、相机列表、登录、
// 审计日志、管账号、读和替换工位文件和流程、锁、运行（开始、停止、状态）、工位留着的帧、
// WebSocket 推送（第 4 节）和界面的静态文件（3.9）。
// 本机来的请求不带令牌时按 viewer 处理，别的电脑来的要先登录（第 2 节）。
#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "acceleration.h"
#include "oi/registry.h"
#include "oi/status.h"
#include "oi/types.h"
#include "password_hash.h"
#include "training_setup.h"

namespace oi {
namespace station {

struct StationServerOptions {
    // 工位文件的路径（UTF-8）。服务信息里的 station_file_name 每次都从磁盘上现在的文件读。
    std::string station_file;
    // Host 头另外允许的主机名，比如工控机的计算机名（3.10）。
    std::vector<std::string> allowed_hosts;
    // WebSocket 握手的 Origin 头另外允许的来源，比如开发时跑在别的端口上的界面
    // "http://localhost:5173"（3.10）。
    std::vector<std::string> allowed_origins;
    // 账号文件（UTF-8 路径）。空表示没有账号：登录返回 409，只能监听本机地址。
    std::string users_file;
    // 数据目录（UTF-8 路径），审计日志 audit.jsonl 写在这里。空表示不写审计日志（只用于测试）。
    std::string data_dir;
    // 界面目录（UTF-8 路径）：不在 /api/ 下的 GET 从这里给文件（3.9）。空表示没有界面，这些路径
    // 都返回 404。
    std::string ui_dir;
    // 安装程序带的训练工具（--training-tools）。没有时不能装训练环境（3.19）。
    TrainingTools training_tools;
    // 装好的 python/ 目录（python::installedHome()），空表示不能用 Python 算子（3.32）。
    std::string python_home;
    // 用这个 Python 解释器，不用 python_home 里的（--python，开发时用）。
    std::string python_interpreter;
    // infer.tensorrt 插件的两个函数（findAccelerationPlugin），空表示没有显卡加速（3.25）。
    AccelerationPlugin acceleration;
    // 每个工位留着最近几帧（3.8），0 表示不留。
    std::size_t keep_frames = 4;
    // 存图（工位文件的 save_images）写文件的函数，见 image_file.h。空表示这个版本不能存图：
    // 工位文件里有要存图的工位时开始运行失败。
    std::function<Status(const std::string& utf8_path, const Image& image)> write_image;

    // 下面几项只有测试会改。
    std::function<std::vector<GpuInfo>(const std::string& work_dir)> find_gpus;
    std::chrono::milliseconds gpu_boot_wait{30000};  // 自动开始运行以前最多等显卡这么久
    RuntimePackage runtime_package = defaultRuntimePackage();
    std::function<Status(const std::string& source, const std::string& proxy)> check_sites;
    std::function<std::chrono::system_clock::time_point()> clock;  // 空时用系统时钟
    std::chrono::seconds token_lifetime{12 * 3600};
    Argon2Params password_hash;                           // 新密码的哈希用的参数
    std::chrono::seconds lock_lifetime{120};              // 锁多久没续期就失效（3.7）
    std::chrono::milliseconds lock_sweep_interval{1000};  // 多久查一次过期的锁
    std::chrono::milliseconds camera_tune_idle{30000};  // 调曝光多久没有请求就放开相机（3.31）
    std::function<bool(const std::string& client)> is_local;  // 空时用 isLoopbackAddress
    std::function<void()> on_record_decode;  // 仅在实际解码记录图时调用
};

class StationServer {
public:
    // registry 要比服务活得久。服务只往里加减 Python 算子（3.32），别的只读。
    StationServer(Registry& registry, StationServerOptions options);
    ~StationServer();  // 会先 stop()

    StationServer(const StationServer&) = delete;
    StationServer& operator=(const StationServer&) = delete;

    // 读账号文件，在 address:port 上监听（port 为 0 时由系统分配），写审计日志 service.start。
    // 成功返回时已经能接受连接，请求在后台线程里处理。只能成功调用一次。出错的情况：界面目录不在
    // （kNotFound）；账号文件读不了或格式不对（kNotFound、kInvalidArgument）；监听本机以外的地址
    // 却没有账号（kFailedPrecondition）；端口被占用、地址不对（kUnavailable）；写不了审计日志
    // （kInternal）。
    Status start(const std::string& address, int port);

    // 实际监听的端口，start() 成功以后才有意义。
    int port() const;

    // 启动后自动开始运行（--auto-start）：同 POST /api/v1/run/start，算服务自己开始的（审计日志里
    // user 为 null）。显卡加速开着，但是驱动还没准备好（刚开机）时，先等一会儿。start() 成功以后
    // 调用，开始做完才返回。
    Status startRun();

    // 不再接受新连接，断开 WebSocket 连接（1001），等后台线程退出（正在处理的请求做完），停止运行
    // （写审计日志 run.stop），再写审计日志 service.stop。可以重复调用。
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace station
}  // namespace oi
