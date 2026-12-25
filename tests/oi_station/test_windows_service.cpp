// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// Windows 服务集成测试（只在 Windows 上编译；没有管理员权限时返回 77 给 CTest SKIP_RETURN_CODE）：
//   1. 用临时服务名 --install-service 注册服务（并验证重复调用更新不报错、失败恢复配置正确）。
//   2. sc start 启动服务，轮询 GET /api/v1/info 直到回复 200。
//   3. sc stop 停止服务，等待 SERVICE_STOPPED。
//   4. --uninstall-service 删除服务，确认服务不再存在。
//   5. 检查日志文件里包含带毫秒时间戳的启动与停止记录。

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <httplib.h>
#include <windows.h>

#include <chrono>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "api_json.h"
#include "child_process.h"
#include "windows_service.h"

namespace {

namespace fs = std::filesystem;
using oi::station::Json;

constexpr int kSkipCode = 77;
int g_failures = 0;

#define CHECK(cond)                                                                          \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " << #cond << "\n"; \
            ++g_failures;                                                                    \
        }                                                                                    \
    } while (0)

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &out[0], n);
    return out;
}

std::string wideToUtf8(const wchar_t* s, int len) {
    if (s == nullptr || len <= 0) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, len, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, len, &out[0], n, nullptr, nullptr);
    return out;
}

bool hasServiceAdminPrivilege() {
    SC_HANDLE scm =
        OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE);
    if (scm == nullptr) return false;
    CloseServiceHandle(scm);
    return true;
}

int runProcess(const std::string& exe, const std::vector<std::string>& args,
               const fs::path& cwd = {}) {
    std::string cmd = oi::quoteWindowsArg(exe);
    for (const auto& a : args) {
        cmd.push_back(' ');
        cmd.append(oi::quoteWindowsArg(a));
    }
    std::wstring cmd_w = utf8ToWide(cmd);
    const std::wstring cwd_w = cwd.empty() ? std::wstring{} : cwd.wstring();
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, &cmd_w[0], nullptr, nullptr, FALSE, 0, nullptr,
                        cwd_w.empty() ? nullptr : cwd_w.c_str(), &si, &pi)) {
        std::cerr << "CreateProcessW failed for: " << cmd << " (err=" << GetLastError() << ")\n";
        return -1;
    }
    const DWORD waited = WaitForSingleObject(pi.hProcess, 60000);
    DWORD code = 1;
    if (waited == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &code);
    } else {
        TerminateProcess(pi.hProcess, 1);
        code = 255;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}

bool queryServiceState(const std::string& name, DWORD* state, bool* exists) {
    *exists = false;
    *state = 0;
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (scm == nullptr) return false;
    SC_HANDLE svc = OpenServiceW(scm, utf8ToWide(name).c_str(), SERVICE_QUERY_STATUS);
    if (svc == nullptr) {
        const DWORD err = GetLastError();
        CloseServiceHandle(scm);
        return err == ERROR_SERVICE_DOES_NOT_EXIST;
    }
    *exists = true;
    SERVICE_STATUS_PROCESS ssp{};
    DWORD needed = 0;
    const BOOL ok =
        QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp),
                             static_cast<DWORD>(sizeof(ssp)), &needed);
    if (ok) *state = ssp.dwCurrentState;
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok != 0;
}

void verifyServiceConfig(const std::string& name, const std::string& expected_station_abs,
                         const std::string& expected_log_abs) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    CHECK(scm != nullptr);
    if (scm == nullptr) return;
    SC_HANDLE svc = OpenServiceW(scm, utf8ToWide(name).c_str(), SERVICE_QUERY_CONFIG);
    CHECK(svc != nullptr);
    if (svc != nullptr) {
        DWORD cfg_needed = 0;
        QueryServiceConfigW(svc, nullptr, 0, &cfg_needed);
        std::vector<BYTE> cfg_buf(cfg_needed);
        CHECK(cfg_needed > 0 &&
              QueryServiceConfigW(svc, reinterpret_cast<LPQUERY_SERVICE_CONFIGW>(cfg_buf.data()),
                                  cfg_needed, &cfg_needed));
        if (cfg_needed >= sizeof(QUERY_SERVICE_CONFIGW)) {
            const auto* cfg = reinterpret_cast<const QUERY_SERVICE_CONFIGW*>(cfg_buf.data());
            const std::string bin_path =
                cfg->lpBinaryPathName != nullptr
                    ? wideToUtf8(cfg->lpBinaryPathName,
                                 static_cast<int>(std::wcslen(cfg->lpBinaryPathName)))
                    : std::string{};
            CHECK(bin_path.find(expected_station_abs) != std::string::npos);
            CHECK(bin_path.find(expected_log_abs) != std::string::npos);
        }

        DWORD needed = 0;
        QueryServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, nullptr, 0, &needed);
        std::vector<BYTE> buf(needed);
        CHECK(needed > 0 && QueryServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, buf.data(),
                                                 needed, &needed));
        if (needed >= sizeof(SERVICE_FAILURE_ACTIONSW)) {
            const auto* fa = reinterpret_cast<const SERVICE_FAILURE_ACTIONSW*>(buf.data());
            CHECK(fa->dwResetPeriod == 86400);
            CHECK(fa->cActions == 3);
            if (fa->cActions == 3 && fa->lpsaActions != nullptr) {
                CHECK(fa->lpsaActions[0].Type == SC_ACTION_RESTART &&
                      fa->lpsaActions[0].Delay == 5000);
                CHECK(fa->lpsaActions[1].Type == SC_ACTION_RESTART &&
                      fa->lpsaActions[1].Delay == 5000);
                CHECK(fa->lpsaActions[2].Type == SC_ACTION_RESTART &&
                      fa->lpsaActions[2].Delay == 60000);
            }
        }
        SERVICE_FAILURE_ACTIONS_FLAG flag{};
        DWORD flag_bytes = 0;
        CHECK(QueryServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG,
                                   reinterpret_cast<LPBYTE>(&flag),
                                   static_cast<DWORD>(sizeof(flag)), &flag_bytes));
        CHECK(flag.fFailureActionsOnNonCrashFailures == TRUE);
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
}

int pickFreePort() {
    httplib::Server probe;
    const int port = probe.bind_to_any_port("127.0.0.1");
    probe.stop();
    return port;
}

std::string readAll(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream oss;
    oss << in.rdbuf();
    return oss.str();
}

}  // namespace

int main() {
    if (!hasServiceAdminPrivilege()) {
        std::cout << "skipping Windows service test (Administrator privileges required)\n";
        return kSkipCode;
    }

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::string service_name =
        "OpenInspectTest_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(stamp);
    const fs::path work_dir =
        fs::temp_directory_path() / fs::u8path("oi_station_服务测试_" + std::to_string(stamp));
    fs::create_directories(work_dir);

    const std::string oi_station = OI_STATION_EXE_PATH;
    const std::string plugins_dir = OI_TEST_PLUGINS_DIR;

    // 无论中途是否失败都确保卸载临时服务并删掉临时目录。
    struct Cleanup {
        std::string exe;
        std::string name;
        fs::path dir;
        ~Cleanup() {
            bool exists = false;
            DWORD state = 0;
            if (queryServiceState(name, &state, &exists) && exists) {
                (void)runProcess(exe, {"--uninstall-service", "--service-name", name});
            }
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    } cleanup{oi_station, service_name, work_dir};

    const fs::path station_file = work_dir / fs::u8path("工位.json");
    {
        std::ofstream out(station_file, std::ios::binary);
        out << R"({
  "format": "openinspect.station",
  "version": 1,
  "name": "服务测试",
  "stations": [
    {"id": "top", "flow": "flow.json", "cameras": [{"driver": "acquire.aravis", "id": "cam1"}]}
  ]
})";
    }
    const fs::path log_file = work_dir / fs::u8path("日志") / "oi_station.log";
    const int port = pickFreePort();
    CHECK(port > 0);

    // 1. --install-service 注册临时服务；第二次以 work_dir
    // 为当前目录传相对路径，验证覆盖更新不报错， 且写入 SCM
    // 服务命令行的是工位文件和日志文件的绝对路径（避免服务以 System32 为工作目录时失效）。
    const std::vector<std::string> install_args = {
        "--install-service", "--service-name",   service_name, station_file.u8string(),
        "--plugins",         plugins_dir,        "--port",     std::to_string(port),
        "--log-file",        log_file.u8string()};
    const std::vector<std::string> rel_install_args = {
        "--install-service", "--service-name",      service_name, "工位.json",
        "--plugins",         plugins_dir,           "--port",     std::to_string(port),
        "--log-file",        "日志\\oi_station.log"};
    CHECK(runProcess(oi_station, install_args) == 0);
    CHECK(runProcess(oi_station, rel_install_args, work_dir) == 0);
    verifyServiceConfig(service_name, fs::absolute(station_file).lexically_normal().u8string(),
                        fs::absolute(log_file).lexically_normal().u8string());

    // 2. sc start 启动服务，轮询 GET /api/v1/info 直到回复 200。
    CHECK(runProcess("sc.exe", {"start", service_name}) == 0);
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(2, 0);
    cli.set_read_timeout(2, 0);
    bool got_info = false;
    const auto start_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() < start_deadline) {
        if (auto res = cli.Get("/api/v1/info")) {
            if (res->status == 200) {
                const Json j = Json::parse(res->body, nullptr, false);
                if (!j.is_discarded() && j.value("service", "") == "oi_station" &&
                    j.value("station_file_name", "") == "服务测试") {
                    got_info = true;
                    break;
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    CHECK(got_info);

    // 3. sc stop 停止服务，等到 SERVICE_STOPPED。
    CHECK(runProcess("sc.exe", {"stop", service_name}) == 0);
    bool stopped = false;
    const auto stop_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() < stop_deadline) {
        DWORD state = 0;
        bool exists = false;
        if (queryServiceState(service_name, &state, &exists) && exists &&
            state == SERVICE_STOPPED) {
            stopped = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    CHECK(stopped);

    // 4. --uninstall-service 删除服务，确认服务没了；重复执行也返回 0。
    CHECK(runProcess(oi_station, {"--uninstall-service", "--service-name", service_name}) == 0);
    {
        DWORD state = 0;
        bool exists = true;
        CHECK(queryServiceState(service_name, &state, &exists) && !exists);
    }
    CHECK(runProcess(oi_station, {"--uninstall-service", "--service-name", service_name}) == 0);

    // 5. 检查日志文件里有带毫秒时间戳的启动和停止记录。
    CHECK(fs::exists(log_file));
    const std::string log_text = readAll(log_file);
    const std::regex start_re(
        R"(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3} oi_station .* listening on)");
    const std::regex stop_re(R"(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3} oi_station stopped)");
    CHECK(std::regex_search(log_text, start_re));
    CHECK(std::regex_search(log_text, stop_re));
    if (g_failures > 0) std::cerr << "log contents:\n" << log_text << "\n";

    if (g_failures == 0) {
        std::cout << "all oi_station Windows service tests passed\n";
    } else {
        std::cerr << g_failures << " check(s) failed\n";
    }
    return g_failures;
}
