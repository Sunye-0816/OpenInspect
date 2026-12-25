// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "local_service.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// 要在 windows.h 后面。
#include <sddl.h>

#include <cstddef>
#include <filesystem>
#include <system_error>
#include <vector>
#endif

namespace oi {

#if defined(_WIN32)

namespace {

Status lastError(const std::string& what) {
    return Status(StatusCode::kInternal,
                  what + ": " + std::system_category().message(static_cast<int>(GetLastError())));
}

bool isSystem() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    alignas(TOKEN_USER) std::byte buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD size = 0;
    const bool system = GetTokenInformation(token, TokenUser, buffer, sizeof(buffer), &size) != 0 &&
                        IsWellKnownSid(reinterpret_cast<const TOKEN_USER*>(buffer)->User.Sid,
                                       WinLocalSystemSid) != 0;
    CloseHandle(token);
    return system;
}

}  // namespace

bool runsAsLocalSystem() {
    static const bool system = isSystem();
    return system;
}

Status allowLocalService(const std::string& dir) {
    // 不继承上一级的（P），里面新建的都照这个（OICI）。LS 是 LocalService，0x1301bf 是读、写、删，
    // 不能改权限；BU 是普通用户，只能读。
    constexpr const wchar_t* kAcl =
        L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1301bf;;;LS)(A;OICI;FRFX;;;BU)";
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(kAcl, SDDL_REVISION_1, &descriptor,
                                                              nullptr)) {
        return lastError("cannot build the permissions of " + dir);
    }
    Status st;
    const std::wstring path = std::filesystem::u8path(dir).wstring();
    const HANDLE handle = CreateFileW(
        path.c_str(), WRITE_DAC, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    // SetSecurityInfo 会把权限一路改到里面的文件，这个只改目录自己。
    if (handle == INVALID_HANDLE_VALUE ||
        !SetKernelObjectSecurity(handle, DACL_SECURITY_INFORMATION, descriptor)) {
        st = lastError("cannot change the permissions of " + dir);
    }
    if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    LocalFree(descriptor);
    return st;
}

Status localServiceToken(void** token) {
    // 名字按系统语言写，所以从 SID 查。
    alignas(SID) std::byte sid[SECURITY_MAX_SID_SIZE];
    DWORD sid_size = sizeof(sid);
    wchar_t name[256];
    wchar_t domain[256];
    DWORD name_size = 256;
    DWORD domain_size = 256;
    SID_NAME_USE use{};
    HANDLE logon = nullptr;
    if (!CreateWellKnownSid(WinLocalServiceSid, nullptr, sid, &sid_size) ||
        !LookupAccountSidW(nullptr, sid, name, &name_size, domain, &domain_size, &use) ||
        !LogonUserW(name, domain, nullptr, LOGON32_LOGON_SERVICE, LOGON32_PROVIDER_DEFAULT,
                    &logon)) {
        return lastError("cannot log on as LocalService");
    }
    // 它的特权里有能冒充别的账号的（SeImpersonatePrivilege），脚本用不着。
    HANDLE restricted = nullptr;
    const bool ok = CreateRestrictedToken(logon, DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr, 0,
                                          nullptr, &restricted) != 0;
    const Status st = ok ? Status::Ok() : lastError("cannot restrict the LocalService token");
    CloseHandle(logon);
    if (st.ok()) *token = restricted;
    return st;
}

#else

bool runsAsLocalSystem() { return false; }

Status allowLocalService(const std::string&) { return Status::Ok(); }

#endif

}  // namespace oi
