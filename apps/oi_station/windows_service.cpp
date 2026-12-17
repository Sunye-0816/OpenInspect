// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "windows_service.h"

#include <chrono>
#include <cstddef>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "station_log.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace oi {
namespace station {

bool isValidServiceName(const std::string& name) {
    if (name.empty() || name.size() > 256) return false;
    for (unsigned char c : name) {
        if (c < 0x20 || c == '/' || c == '\\') return false;
    }
    return true;
}

std::string quoteWindowsArg(const std::string& arg) {
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) return arg;
    std::string out;
    out.push_back('"');
    for (std::size_t i = 0; i < arg.size(); ++i) {
        std::size_t backslashes = 0;
        while (i < arg.size() && arg[i] == '\\') {
            ++backslashes;
            ++i;
        }
        if (i == arg.size()) {
            out.append(backslashes * 2, '\\');
            break;
        }
        if (arg[i] == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out.push_back('"');
        } else {
            out.append(backslashes, '\\');
            out.push_back(arg[i]);
        }
    }
    out.push_back('"');
    return out;
}

std::string buildServiceCommandLine(const std::string& exe_path, const std::string& service_name,
                                    const std::vector<std::string>& startup_args) {
    std::string cmd = quoteWindowsArg(exe_path);
    for (const auto& arg : startup_args) {
        cmd.push_back(' ');
        cmd.append(quoteWindowsArg(arg));
    }
    if (!service_name.empty() && service_name != kDefaultServiceName) {
        cmd.append(" --service-name ");
        cmd.append(quoteWindowsArg(service_name));
    }
    cmd.append(" --service");
    return cmd;
}

#if defined(_WIN32)

namespace {

constexpr DWORD kWaitHintMs = 30000;
constexpr DWORD kRestartShortMs = 5000;
constexpr DWORD kRestartLongMs = 60000;
constexpr DWORD kResetPeriodSec = 86400;  // 一天后清零失败计数

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &out[0], n);
    return out;
}

std::string wideToUtf8(const wchar_t* s, int len) {
    if (len <= 0) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, len, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, len, &out[0], n, nullptr, nullptr);
    return out;
}

std::string win32Message(DWORD err) {
    wchar_t* buf = nullptr;
    const DWORD flags =
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD n =
        FormatMessageW(flags, nullptr, err, 0, reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::string msg;
    if (n > 0 && buf != nullptr) {
        msg = wideToUtf8(buf, static_cast<int>(n));
        while (!msg.empty() && (msg.back() == '\r' || msg.back() == '\n' || msg.back() == ' ')) {
            msg.pop_back();
        }
    }
    if (buf != nullptr) LocalFree(buf);
    if (msg.empty()) msg = "Win32 error " + std::to_string(err);
    return msg;
}

Status scmError(const std::string& action, DWORD err) {
    if (err == ERROR_ACCESS_DENIED) {
        return Status(StatusCode::kPermissionDenied,
                      action + ": administrator privileges are required (run as Administrator)");
    }
    return Status(StatusCode::kInternal, action + ": " + win32Message(err));
}

struct ScHandle {
    SC_HANDLE h = nullptr;
    ScHandle() = default;
    explicit ScHandle(SC_HANDLE handle) : h(handle) {}
    ~ScHandle() {
        if (h != nullptr) CloseServiceHandle(h);
    }
    ScHandle(const ScHandle&) = delete;
    ScHandle& operator=(const ScHandle&) = delete;
    explicit operator bool() const { return h != nullptr; }
};

Status currentExePath(std::string* out) {
    std::wstring buf(260, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, &buf[0], static_cast<DWORD>(buf.size()));
        if (n == 0) {
            return Status(StatusCode::kInternal,
                          "GetModuleFileNameW failed: " + win32Message(GetLastError()));
        }
        if (n < buf.size() - 1) {
            *out = wideToUtf8(buf.data(), static_cast<int>(n));
            return Status::Ok();
        }
        if (buf.size() >= 32768) {
            return Status(StatusCode::kInternal, "executable path is too long");
        }
        buf.resize(buf.size() * 2);
    }
}

struct ActiveService {
    std::wstring name_w;
    std::function<Status()> on_start;
    std::function<void()> on_stop;
    std::atomic<bool>* stop_flag = nullptr;
    SERVICE_STATUS_HANDLE handle = nullptr;
    std::mutex status_mutex;
    SERVICE_STATUS status{};
    DWORD checkpoint = 0;
    Status start_status = Status::Ok();
};

ActiveService* g_active_service = nullptr;

void reportStatus(ActiveService* svc, DWORD state, DWORD win32_exit, DWORD specific_exit,
                  DWORD wait_hint) {
    std::lock_guard<std::mutex> lock(svc->status_mutex);
    if (svc->handle == nullptr) return;
    svc->status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    svc->status.dwCurrentState = state;
    svc->status.dwWin32ExitCode = win32_exit;
    svc->status.dwServiceSpecificExitCode = specific_exit;
    svc->status.dwWaitHint = wait_hint;
    if (state == SERVICE_RUNNING) {
        svc->status.dwControlsAccepted =
            SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_PRESHUTDOWN;
        svc->status.dwCheckPoint = 0;
    } else if (state == SERVICE_STOPPED) {
        svc->status.dwControlsAccepted = 0;
        svc->status.dwCheckPoint = 0;
    } else {
        svc->status.dwControlsAccepted = 0;
        svc->status.dwCheckPoint = ++svc->checkpoint;
    }
    SetServiceStatus(svc->handle, &svc->status);
}

// 启动或停止耗时较长（加载模型、写完存图队列）时定期推进 checkpoint，避免 SCM 误判超时。
class PendingTicker {
public:
    PendingTicker(ActiveService* svc, DWORD state) : svc_(svc), state_(state) {
        thread_ = std::thread([this] {
            while (!done_.load(std::memory_order_relaxed)) {
                for (int i = 0; i < 50 && !done_.load(std::memory_order_relaxed); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                if (!done_.load(std::memory_order_relaxed)) {
                    reportStatus(svc_, state_, NO_ERROR, 0, kWaitHintMs);
                }
            }
        });
    }
    ~PendingTicker() {
        done_.store(true, std::memory_order_relaxed);
        if (thread_.joinable()) thread_.join();
    }

private:
    ActiveService* svc_;
    DWORD state_;
    std::atomic<bool> done_{false};
    std::thread thread_;
};

DWORD WINAPI serviceControlHandler(DWORD control, DWORD event_type, LPVOID event_data,
                                   LPVOID context) {
    (void)event_type;
    (void)event_data;
    auto* svc = static_cast<ActiveService*>(context);
    if (svc == nullptr) return ERROR_CALL_NOT_IMPLEMENTED;
    switch (control) {
        case SERVICE_CONTROL_INTERROGATE: {
            std::lock_guard<std::mutex> lock(svc->status_mutex);
            if (svc->handle != nullptr) SetServiceStatus(svc->handle, &svc->status);
            return NO_ERROR;
        }
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
        case SERVICE_CONTROL_PRESHUTDOWN:
            reportStatus(svc, SERVICE_STOP_PENDING, NO_ERROR, 0, kWaitHintMs);
            svc->stop_flag->store(true, std::memory_order_relaxed);
            return NO_ERROR;
        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

VOID WINAPI serviceMain(DWORD argc, LPWSTR* argv) {
    (void)argc;
    (void)argv;
    ActiveService* svc = g_active_service;
    if (svc == nullptr) return;
    svc->handle = RegisterServiceCtrlHandlerExW(svc->name_w.c_str(), &serviceControlHandler, svc);
    if (svc->handle == nullptr) {
        const std::string msg =
            "RegisterServiceCtrlHandlerExW failed: " + win32Message(GetLastError());
        logError("error: " + msg);
        svc->start_status = Status(StatusCode::kInternal, msg);
        return;
    }
    reportStatus(svc, SERVICE_START_PENDING, NO_ERROR, 0, kWaitHintMs);
    Status start_st;
    {
        PendingTicker ticker(svc, SERVICE_START_PENDING);
        start_st = svc->on_start();
    }
    if (!start_st.ok()) {
        svc->start_status = start_st;
        // 用非 0 服务退出码报停止，让 SCM 按恢复设置自动重启。
        reportStatus(svc, SERVICE_STOPPED, ERROR_SERVICE_SPECIFIC_ERROR, 1, 0);
        return;
    }
    reportStatus(svc, SERVICE_RUNNING, NO_ERROR, 0, 0);
    while (!svc->stop_flag->load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    reportStatus(svc, SERVICE_STOP_PENDING, NO_ERROR, 0, kWaitHintMs);
    {
        PendingTicker ticker(svc, SERVICE_STOP_PENDING);
        svc->on_stop();
    }
    reportStatus(svc, SERVICE_STOPPED, NO_ERROR, 0, 0);
}

}  // namespace

Status runWindowsService(const std::string& service_name, std::function<Status()> on_start,
                         std::function<void()> on_stop, std::atomic<bool>* stop_flag) {
    if (!isValidServiceName(service_name)) {
        return Status(StatusCode::kInvalidArgument, "invalid Windows service name");
    }
    ActiveService svc;
    svc.name_w = utf8ToWide(service_name);
    svc.on_start = std::move(on_start);
    svc.on_stop = std::move(on_stop);
    svc.stop_flag = stop_flag;
    g_active_service = &svc;

    std::wstring table_name = svc.name_w;
    SERVICE_TABLE_ENTRYW table[] = {
        {&table_name[0], &serviceMain},
        {nullptr, nullptr},
    };
    const BOOL ok = StartServiceCtrlDispatcherW(table);
    g_active_service = nullptr;
    if (!ok) {
        const DWORD err = GetLastError();
        if (err == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
            return Status(StatusCode::kFailedPrecondition,
                          "--service can only be started by the Windows Service Control Manager");
        }
        return Status(StatusCode::kInternal,
                      "StartServiceCtrlDispatcherW failed: " + win32Message(err));
    }
    return svc.start_status;
}

Status installWindowsService(const std::string& service_name,
                             const std::vector<std::string>& startup_args) {
    std::string exe_path;
    const Status exe_st = currentExePath(&exe_path);
    if (!exe_st.ok()) return exe_st;

    const std::wstring name_w = utf8ToWide(service_name);
    const std::wstring display_w = utf8ToWide("OpenInspect 检测服务");
    std::wstring desc_w = utf8ToWide("OpenInspect 机器视觉检测服务，提供实时检测与界面接口。");
    const std::wstring cmd_w =
        utf8ToWide(buildServiceCommandLine(exe_path, service_name, startup_args));

    ScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE));
    if (!scm) return scmError("cannot open Service Control Manager", GetLastError());

    ScHandle svc(CreateServiceW(scm.h, name_w.c_str(), display_w.c_str(), SERVICE_ALL_ACCESS,
                                SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                                cmd_w.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr));
    if (!svc) {
        const DWORD err = GetLastError();
        if (err != ERROR_SERVICE_EXISTS) {
            return scmError("cannot create service '" + service_name + "'", err);
        }
        // 同名服务已存在时更新命令行与配置（升级、改选项）。
        svc.h = OpenServiceW(scm.h, name_w.c_str(), SERVICE_CHANGE_CONFIG | SERVICE_START);
        if (!svc)
            return scmError("cannot open existing service '" + service_name + "'", GetLastError());
        if (!ChangeServiceConfigW(svc.h, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
                                  SERVICE_ERROR_NORMAL, cmd_w.c_str(), nullptr, nullptr, nullptr,
                                  L"LocalSystem", L"", display_w.c_str())) {
            return scmError("cannot update service '" + service_name + "'", GetLastError());
        }
    }

    SERVICE_DESCRIPTIONW desc{};
    desc.lpDescription = &desc_w[0];
    if (!ChangeServiceConfig2W(svc.h, SERVICE_CONFIG_DESCRIPTION, &desc)) {
        return scmError("cannot set service description", GetLastError());
    }

    // 失败自动重启：前两次 5 秒，之后 60 秒；1 天后清零失败计数。
    SC_ACTION actions[3] = {
        {SC_ACTION_RESTART, kRestartShortMs},
        {SC_ACTION_RESTART, kRestartShortMs},
        {SC_ACTION_RESTART, kRestartLongMs},
    };
    SERVICE_FAILURE_ACTIONSW failure{};
    failure.dwResetPeriod = kResetPeriodSec;
    failure.lpRebootMsg = nullptr;
    failure.lpCommand = nullptr;
    failure.cActions = 3;
    failure.lpsaActions = actions;
    if (!ChangeServiceConfig2W(svc.h, SERVICE_CONFIG_FAILURE_ACTIONS, &failure)) {
        return scmError("cannot set service failure actions", GetLastError());
    }

    SERVICE_FAILURE_ACTIONS_FLAG flag{};
    flag.fFailureActionsOnNonCrashFailures = TRUE;
    if (!ChangeServiceConfig2W(svc.h, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG, &flag)) {
        return scmError("cannot enable non-crash failure actions", GetLastError());
    }
    return Status::Ok();
}

Status uninstallWindowsService(const std::string& service_name) {
    const std::wstring name_w = utf8ToWide(service_name);
    ScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
    if (!scm) return scmError("cannot open Service Control Manager", GetLastError());

    ScHandle svc(OpenServiceW(scm.h, name_w.c_str(), SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE));
    if (!svc) {
        const DWORD err = GetLastError();
        if (err == ERROR_SERVICE_DOES_NOT_EXIST) {
            return Status(StatusCode::kNotFound, "service '" + service_name + "' is not installed");
        }
        return scmError("cannot open service '" + service_name + "'", err);
    }

    SERVICE_STATUS_PROCESS ssp{};
    DWORD needed = 0;
    if (QueryServiceStatusEx(svc.h, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp),
                             static_cast<DWORD>(sizeof(ssp)), &needed) &&
        ssp.dwCurrentState != SERVICE_STOPPED) {
        if (ssp.dwCurrentState != SERVICE_STOP_PENDING) {
            SERVICE_STATUS ignored{};
            if (!ControlService(svc.h, SERVICE_CONTROL_STOP, &ignored)) {
                const DWORD err = GetLastError();
                if (err != ERROR_SERVICE_NOT_ACTIVE) {
                    return scmError("cannot stop service '" + service_name + "'", err);
                }
            }
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (std::chrono::steady_clock::now() < deadline) {
            if (!QueryServiceStatusEx(svc.h, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp),
                                      static_cast<DWORD>(sizeof(ssp)), &needed) ||
                ssp.dwCurrentState == SERVICE_STOPPED) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        if (ssp.dwCurrentState != SERVICE_STOPPED) {
            return Status(StatusCode::kDeadlineExceeded,
                          "timed out waiting for service '" + service_name +
                              "' to stop (the service may still be stopping; try again later)");
        }
    }

    if (!DeleteService(svc.h)) {
        const DWORD err = GetLastError();
        if (err != ERROR_SERVICE_MARKED_FOR_DELETE) {
            return scmError("cannot delete service '" + service_name + "'", err);
        }
    }
    // 关掉句柄后等 SCM 彻底移除登记，免得紧接着查询还能查到。
    CloseServiceHandle(svc.h);
    svc.h = nullptr;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        SC_HANDLE probe = OpenServiceW(scm.h, name_w.c_str(), SERVICE_QUERY_STATUS);
        if (probe == nullptr) break;
        CloseServiceHandle(probe);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return Status::Ok();
}

#else

Status runWindowsService(const std::string& service_name, std::function<Status()> on_start,
                         std::function<void()> on_stop, std::atomic<bool>* stop_flag) {
    (void)service_name;
    (void)on_start;
    (void)on_stop;
    (void)stop_flag;
    return Status(StatusCode::kUnavailable, "--service is only supported on Windows");
}

Status installWindowsService(const std::string& service_name,
                             const std::vector<std::string>& startup_args) {
    (void)service_name;
    (void)startup_args;
    return Status(StatusCode::kUnavailable, "--install-service is only supported on Windows");
}

Status uninstallWindowsService(const std::string& service_name) {
    (void)service_name;
    return Status(StatusCode::kUnavailable, "--uninstall-service is only supported on Windows");
}

#endif

}  // namespace station
}  // namespace oi
