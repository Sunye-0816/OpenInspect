// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "oi/platform.h"

#include <filesystem>
#include <string>
#include <system_error>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <stdlib.h>
#include <windows.h>
#else
#include <dlfcn.h>
#include <stdlib.h>

#include <cerrno>
#include <cstring>
#endif

namespace fs = std::filesystem;

namespace oi {
namespace {

#if defined(_WIN32)

// UTF-8 转 UTF-16。输入不是合法的 UTF-8 时返回 false。
bool toWide(const std::string& s, std::wstring* out) {
    out->clear();
    if (s.empty()) return true;
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(),
                                      static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return false;
    out->resize(static_cast<std::size_t>(n));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()),
                               &(*out)[0], n) == n;
}

std::string toUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                      nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &out[0], n, nullptr,
                        nullptr);
    return out;
}

// 系统错误码和系统给的说明（按系统语言，转成 UTF-8）。
std::string systemError(DWORD code) {
    wchar_t* buf = nullptr;
    const DWORD len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::wstring text;
    if (len > 0 && buf != nullptr) text.assign(buf, len);
    if (buf != nullptr) LocalFree(buf);
    while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' ')) {
        text.pop_back();
    }
    std::string msg = "error " + std::to_string(code);
    if (!text.empty()) msg += ": " + toUtf8(text);
    return msg;
}

#endif

}  // namespace

Status loadLibrary(const std::string& path, void** handle) {
    if (handle == nullptr) return {StatusCode::kInvalidArgument, "null handle for loadLibrary"};
    *handle = nullptr;
    if (path.empty()) return {StatusCode::kInvalidArgument, "empty library path"};

    std::error_code ec;
    fs::path abs = fs::absolute(fs::u8path(path), ec);
    if (ec) return {StatusCode::kNotFound, path + ": " + ec.message()};
    if (!fs::is_regular_file(abs, ec)) return {StatusCode::kNotFound, path + ": no such file"};

#if defined(_WIN32)
    // LOAD_WITH_ALTERED_SEARCH_PATH 要求绝对路径，并且分隔符必须是反斜杠。
    abs.make_preferred();
    // 加载失败时不让系统弹出错误对话框（例如文件不是合法的 DLL）：无人值守的工控机和 CI 上没人点，
    // 程序会一直卡住。只改当前线程，加载完恢复。
    DWORD old_mode = 0;
    const bool mode_changed =
        SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &old_mode) != FALSE;
    HMODULE h = LoadLibraryExW(abs.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    const DWORD error = GetLastError();
    if (mode_changed) SetThreadErrorMode(old_mode, nullptr);
    if (h == nullptr) return {StatusCode::kNotFound, path + ": " + systemError(error)};
    *handle = reinterpret_cast<void*>(h);
#else
    void* h = dlopen(abs.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (h == nullptr) {
        const char* e = dlerror();
        return {StatusCode::kNotFound, path + ": " + (e ? e : "unknown dlopen error")};
    }
    *handle = h;
#endif
    return Status::Ok();  // 有意不卸载
}

void* findSymbol(void* handle, const char* name) {
    // dlsym(nullptr, ...) 在一些平台上表示在全局范围里找，这里不允许。
    if (handle == nullptr || name == nullptr) return nullptr;
#if defined(_WIN32)
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(handle), name));
#else
    return dlsym(handle, name);
#endif
}

std::string modulePath(const void* address) {
    if (address == nullptr) return {};
#if defined(_WIN32)
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCWSTR>(address), &module)) {
        return {};
    }
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(module, &buf[0], static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size()) {
            buf.resize(n);
            break;
        }
        if (buf.size() >= 32768) return {};  // 超过 Windows 的路径长度上限
        buf.resize(buf.size() * 2);
    }
    return fs::path(buf).u8string();
#else
    Dl_info info{};
    if (dladdr(address, &info) == 0 || info.dli_fname == nullptr || info.dli_fname[0] == '\0') {
        return {};
    }
    std::error_code ec;
    const fs::path abs = fs::absolute(fs::path(info.dli_fname), ec);
    if (ec) return {};
    return abs.lexically_normal().u8string();
#endif
}

Status setEnvironmentVariable(const std::string& name, const std::string& value) {
    if (name.empty() || name.find('=') != std::string::npos ||
        name.find('\0') != std::string::npos) {
        return {StatusCode::kInvalidArgument, "invalid environment variable name '" + name + "'"};
    }
    if (value.empty() || value.find('\0') != std::string::npos) {
        return {StatusCode::kInvalidArgument,
                "environment variable '" + name + "' needs a non-empty value"};
    }
#if defined(_WIN32)
    std::wstring wname;
    std::wstring wvalue;
    if (!toWide(name, &wname) || !toWide(value, &wvalue)) {
        return {StatusCode::kInvalidArgument,
                "environment variable '" + name + "' is not valid UTF-8"};
    }
    // 系统的环境块：GetEnvironmentVariableW 读的是它，之后才初始化环境表的 C 运行库也从它复制。
    if (!SetEnvironmentVariableW(wname.c_str(), wvalue.c_str())) {
        return {StatusCode::kInternal,
                "SetEnvironmentVariableW(" + name + "): " + systemError(GetLastError())};
    }
    // 本模块所用 C 运行库的环境表：getenv 读的是它。
    if (_wputenv_s(wname.c_str(), wvalue.c_str()) != 0) {
        return {StatusCode::kInternal, "_wputenv_s(" + name + ") failed"};
    }
    // 预编译的第三方动态库（例如 ONNX Runtime）用发行版的 ucrtbase.dll。本模块是调试版时用的是
    // ucrtbased.dll，两者的环境表各自独立，所以 ucrtbase.dll 已经加载时也更新它的。
    if (HMODULE ucrt = GetModuleHandleW(L"ucrtbase.dll")) {
        using WPutEnvFn = int(__cdecl*)(const wchar_t*, const wchar_t*);
        auto fn = reinterpret_cast<WPutEnvFn>(findSymbol(ucrt, "_wputenv_s"));
        if (fn != nullptr && fn(wname.c_str(), wvalue.c_str()) != 0) {
            return {StatusCode::kInternal, "ucrtbase _wputenv_s(" + name + ") failed"};
        }
    }
#else
    if (setenv(name.c_str(), value.c_str(), 1) != 0) {
        return {StatusCode::kInternal, "setenv(" + name + "): " + std::strerror(errno)};
    }
#endif
    return Status::Ok();
}

}  // namespace oi
