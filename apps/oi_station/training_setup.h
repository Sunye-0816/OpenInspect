// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 装训练环境（docs/api/service-api.md 3.19）要用的：安装程序带的训练工具、这台电脑的显卡、下载的
// 网站连不连得上、训练目录。真正的下载和安装由训练程序做（python/oi_tools/training_env.py）。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "api_json.h"
#include "oi/status.h"

namespace oi {
namespace station {

// 安装程序的“模型训练”组件装出来的目录，用 --training-tools 给服务：
//   oi_tools/                        训练工具，包清单 training_packages.json 也在里面
//   uv.exe（别的系统上是 uv）        下载 Python、装包的程序；没有时不能装，只能用已经装好的环境
struct TrainingTools {
    std::string dir;  // 空表示没有
    std::string uv;   // uv 的绝对路径，没有时为空
    // 包清单里的：清单的版本，要的 Python 版本，两种电脑大约要占多少磁盘
    std::string packages, python;
    std::uint64_t cpu_bytes = 0, cuda_bytes = 0;
};

// 目录里没有训练工具、包清单读不了时返回错误。
Status loadTrainingTools(const std::string& dir, TrainingTools* out);

struct GpuInfo {
    std::string name, driver;
    // 为什么不能用来训练："driver_too_old"、"not_supported"（太旧的型号）；能用时为空
    std::string problem;
    double compute = 0;  // 计算能力，例如 8.9；0 表示不知道
};

// nvidia-smi 的一行：“名字, 驱动版本, 计算能力”，太旧的驱动没有第三项。看不懂时返回 false。
bool parseGpuLine(const std::string& line, GpuInfo* out);

// 这台电脑上的 NVIDIA 显卡。work_dir 是一个已经在的目录。没有显卡、没装驱动时是空的。
std::vector<GpuInfo> findNvidiaGpus(const std::string& work_dir);

// 代理写成 http://<主机>:<端口>，不能带用户名和密码。
bool parseProxy(const std::string& proxy, std::string* host, std::uint16_t* port);

// 要下载的网站是不是都连得上。source 是 "official" 或 "china"，proxy 为空时直接连。
Status checkDownloadSites(const std::string& source, const std::string& proxy);

// 训练目录能不能用：绝对路径、在本机的盘上，目录不在或者是空的。只看不改。
// Windows 上还要直接放在盘的根目录下，而且那个盘有权限管理（NTFS）：上一级目录要是别人能改名，
// 就能把整个训练目录换掉，而服务是用系统账号运行里面的程序的。
Status checkTrainingDir(const std::string& dir);
// 新建一个目录（已经有的空目录重新建），Windows
// 上只有系统、管理员和运行服务的账号能写，别人只能看： 服务用系统账号运行、加载里面的文件。
Status createProtectedDir(const std::string& dir);

}  // namespace station
}  // namespace oi
