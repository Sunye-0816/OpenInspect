// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// Windows 服务模式（任务 025）：
//   --service           给 Windows 服务管理器（SCM）启动时用，走 StartServiceCtrlDispatcherW
//   --install-service   用 CreateServiceW / ChangeServiceConfigW 注册或更新服务
//   --uninstall-service 停止并删除服务
// 平台相关代码集中在 windows_service.cpp 的 #if defined(_WIN32) 分支里；其它平台调用时返回
// kUnavailable 错误。命令行参数转义和名称校验是纯 C++ 函数，全平台可测。
#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <vector>

#include "oi/status.h"

namespace oi {
namespace station {

constexpr char kDefaultServiceName[] = "OpenInspect";

// 校验服务名（非空、不超过 256 字节、不含 / \ 及控制字符）。
bool isValidServiceName(const std::string& name);

// 按 Windows CommandLineToArgvW 逆规则给单个参数加引号和反斜杠转义。
std::string quoteWindowsArg(const std::string& arg);

// 拼出服务管理器启动用的完整命令行：<exe_path> <startup_args...> [--service-name <name>]
// --service。
std::string buildServiceCommandLine(const std::string& exe_path, const std::string& service_name,
                                    const std::vector<std::string>& startup_args);

// Windows 服务主循环：向 SCM 报 START_PENDING -> 调 on_start -> 报 RUNNING -> 等待 stop_flag ->
// 报 STOP_PENDING -> 调 on_stop -> 报 STOPPED。启动失败时用非 0 服务退出码报停止，触发恢复重启。
Status runWindowsService(const std::string& service_name, std::function<Status()> on_start,
                         std::function<void()> on_stop, std::atomic<bool>* stop_flag);

// 注册或更新同名 Windows 服务（自动启动、LocalSystem、失败 5s/5s/60s 自动重启、一天清零计数）。
Status installWindowsService(const std::string& service_name,
                             const std::vector<std::string>& startup_args);

// 若服务在运行则先停止并等待停下，然后删除服务。
Status uninstallWindowsService(const std::string& service_name);

}  // namespace station
}  // namespace oi
