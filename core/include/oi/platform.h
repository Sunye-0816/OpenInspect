// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 插件用到的少量和操作系统有关的功能。按 AGENTS.md 第 8 节，平台相关代码集中在核心里，
// 插件调用这里的函数，不直接调用 dlopen、LoadLibraryExW、setenv 这类系统 API。
// 本文件是契约文件（见 AGENTS.md 第 3 节）。
#pragma once

#include <string>

#include "oi/status.h"

namespace oi {

// 按路径（UTF-8）加载一个动态库，成功时 *handle 是不透明的句柄。相对路径先按当前目录转成绝对路径。
// 动态库在进程生命周期内不卸载；同一个文件加载多次得到同一个句柄。
// Windows 上用 LoadLibraryExW(LOAD_WITH_ALTERED_SEARCH_PATH)：这个动态库依赖的其它 DLL
// 先在它自己所在的目录里找，不会先用到 System32 里同名的旧版本。
// macOS、Linux 上用 dlopen(RTLD_NOW | RTLD_LOCAL)。
// 文件不存在或加载失败返回 kNotFound，消息里带路径和系统给的原因。
Status loadLibrary(const std::string& path, void** handle);

// 在 loadLibrary 得到的句柄里查找导出符号，找不到返回 nullptr。
void* findSymbol(void* handle, const char* name);

// 包含 address 的动态库或可执行文件的绝对路径（UTF-8），找不到返回空字符串。
// address 可以是这个模块里任意函数或变量的地址。插件用它找自己所在的目录，例如在插件里写
//   static const char kAnchor = 0;
//   const std::string plugin_path = oi::modulePath(&kAnchor);
std::string modulePath(const void* address);

// 设置本进程的环境变量，之后加载的动态库也能读到。Windows 上同时更新系统的环境块和 C 运行库的副本。
// 名字不能为空、不能含 '='，值不能为空（各平台对空值的处理不一致），否则返回 kInvalidArgument。
// 不是线程安全的：别的线程可能同时读写环境变量时不要调用。
Status setEnvironmentVariable(const std::string& name, const std::string& value);

}  // namespace oi
