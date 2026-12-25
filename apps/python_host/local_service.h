// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 用户写的脚本用什么账号跑（任务 045）。Windows 服务是系统账号，什么都能改，所以从它起的脚本换成
// 系统自带的低权限账号 LocalService：改不了程序、设置和别的数据，读不到账号文件、证书私钥这些
// 只给系统和管理员的文件（FileAccess::kPrivate）。人自己起的程序不换，脚本的权限和他一样。
#pragma once

#include <string>

#include "oi/status.h"

namespace oi {

// 这个程序是不是在用 Windows 的系统账号（LocalSystem）跑。别的系统上总是 false。
bool runsAsLocalSystem();

// 让 LocalService 能在 dir 里建、改、删文件，别的用户只能读。dir 必须已经在。
// 只改这个目录自己的权限，不去碰里面已经有的：里面可能有脚本放的链接，指着别的地方。
Status allowLocalService(const std::string& dir);

#if defined(_WIN32)
// LocalService 的令牌（HANDLE，用完要 CloseHandle），去掉了它的全部特权。只有系统账号拿得到。
Status localServiceToken(void** token);

// 共享内存的权限：系统、管理员和 LocalService 能读写，写成 SDDL。
constexpr wchar_t kLocalServiceObjectAcl[] = L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;LS)";
#endif

}  // namespace oi
