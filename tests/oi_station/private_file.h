// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 查一个文件是不是只有系统、管理员和文件的所有者能读写（FileAccess::kPrivate，见 file_write.h）。
// Windows 上用它的测试要链接 advapi32。
#pragma once

#include <algorithm>
#include <filesystem>
#include <string>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
// 它自己包含 windows.h。直接包含 windows.h 会带进旧的 winsock.h，之后再包含 httplib.h 就重复定义。
#include <winsock2.h>
// 要在 windows.h 后面。
#include <aclapi.h>
#include <sddl.h>
#endif

namespace station_test {

inline bool isPrivate(const std::filesystem::path& path) {
#if defined(_WIN32)
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr,
                              nullptr, nullptr, nullptr, &descriptor) != ERROR_SUCCESS)
        return false;
    wchar_t* text = nullptr;
    const bool ok =
        ConvertSecurityDescriptorToStringSecurityDescriptorW(
            descriptor, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &text, nullptr) != 0;
    const std::wstring dacl = ok ? text : L"";
    LocalFree(text);
    LocalFree(descriptor);
    // P 是不继承目录的权限。
    return dacl.find(L"D:P") == 0 && std::count(dacl.begin(), dacl.end(), L'(') == 3 &&
           dacl.find(L";;;SY)") != std::wstring::npos &&
           dacl.find(L";;;BA)") != std::wstring::npos && dacl.find(L";;;OW)") != std::wstring::npos;
#else
    return (std::filesystem::status(path).permissions() & std::filesystem::perms::mask) ==
           (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
#endif
}

}  // namespace station_test
