// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// Windows 服务集成测试（只在 Windows 上编译；没有管理员权限时返回 77 给 CTest SKIP_RETURN_CODE）：
//   1. 用临时服务名 --install-service 注册服务（并验证重复调用更新不报错、失败恢复配置正确）。
//   2. sc start 启动服务，轮询 GET /api/v1/info 直到回复 200。
//   3. sc stop 停止服务，等待 SERVICE_STOPPED。
//   4. --uninstall-service 删除服务，确认服务不再存在。
//   5. 检查日志文件里包含带毫秒时间戳的启动与停止记录。
//   6. 有真的 Python 时（OI_TEST_PYTHON）：服务是系统账号，Python 算子要用低权限的 LocalService
//      跑，读不了账号文件，写不了别处，图照样传得过去。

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
#include "password_hash.h"
#include "users_file.h"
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

#if defined(OI_TEST_PYTHON)
// 把自己用的账号、特权的个数、能读写哪些文件写在名字里；跑的时候图反色，再在自己的目录里写个文件。
// 程序目录能不能写要看装在哪，由安装包的试装来查。
const char kProbe[] = R"py(import ctypes
import os
import pathlib
import subprocess

import openinspect as oi

STATION_DIR = pathlib.Path(os.getcwd()).parents[2]


def allowed(path, mode):
    try:
        with open(path, mode):
            return True
    except PermissionError:
        return False


def user():
    name = ctypes.create_unicode_buffer(256)
    size = ctypes.c_uint32(256)
    ctypes.windll.advapi32.GetUserNameW(name, ctypes.byref(size))
    return name.value


def privileges():
    text = subprocess.run(["whoami", "/priv", "/fo", "csv", "/nh"], capture_output=True).stdout
    return len([line for line in text.splitlines() if line.strip()])


LABEL = " / ".join([
    user(),
    f"privileges {privileges()}",
    f"accounts {allowed(STATION_DIR / 'users.json', 'rb')}",
    f"scripts {allowed(STATION_DIR / 'python' / 'planted.py', 'wb')}",
    f"temp {pathlib.Path(os.environ['TEMP']) == pathlib.Path(os.getcwd())}",
])


class Probe(oi.Operator):
    label = LABEL
    inputs = [oi.Port("image", oi.Image)]
    outputs = [oi.Port("image", oi.Image), oi.Port("wrote", str)]

    def run(self, image):
        pathlib.Path("note.txt").write_text("ok", encoding="utf-8")
        return {"image": 255 - image, "wrote": pathlib.Path("note.txt").read_text(encoding="utf-8")}
)py";

void writePythonFiles(const fs::path& dir) {
    fs::create_directories(dir / "python");
    std::ofstream(dir / "python" / "probe.py", std::ios::binary) << kProbe;
    oi::station::Argon2Params cheap;  // 便宜的参数，测试跑得快
    cheap.memory_kib = 8;
    cheap.passes = 1;
    cheap.lanes = 1;
    oi::station::UsersFile users;
    oi::station::UserAccount zhang;
    zhang.name = "zhang";
    zhang.role = oi::station::Role::kEngineer;
    CHECK(oi::station::hashPassword("password", cheap, &zhang.password_hash).ok());
    users.users.push_back(zhang);
    CHECK(oi::station::saveUsersFile((dir / "users.json").u8string(), users).ok());
}

Json parsed(const httplib::Result& res) {
    Json j = res ? Json::parse(res->body, nullptr, false) : Json();
    if (!res || res->status != 200 || !j.is_object()) {
        ++g_failures;
        std::cerr << "unexpected response: "
                  << (res ? std::to_string(res->status) + " " + res->body : "none") << "\n";
        return Json::object();
    }
    return j;
}

void checkPython(httplib::Client& cli, const fs::path& dir) {
    cli.set_read_timeout(90, 0);  // 第一次读脚本要等 Python 起来
    Json python = parsed(cli.Get("/api/v1/python"));
    CHECK(python["state"] == "ready");
    CHECK(python["operators"].size() == 1);
    CHECK(python["operators"][0]["problem"].is_null());
    // LocalService 去掉特权以后只剩一个 SeChangeNotifyPrivilege。
    const std::string label = python["operators"][0].value("label", "");
    CHECK(label.find(" / privileges 1 / accounts False / scripts False / temp True") !=
          std::string::npos);
    CHECK(label.rfind("SYSTEM", 0) != 0);
    CHECK(!fs::exists(dir / "python" / "planted.py"));

    Json login = parsed(cli.Post(
        "/api/v1/auth/login", R"({"user": "zhang", "password": "password"})", "application/json"));
    const httplib::Headers zhang = {{"Authorization", "Bearer " + login.value("token", "")}};
    const std::string pixels(64 * 48, '\x0a');
    Json sample = parsed(cli.Post("/api/v1/samples?name=a.pgm", zhang, "P5\n64 48\n255\n" + pixels,
                                  "application/octet-stream"));
    const Json flow = {
        {"format", "openinspect.flow"},
        {"version", 1},
        {"inputs", {{{"name", "image"}, {"type", "Image"}}}},
        {"nodes",
         {{{"id", "probe"}, {"op", "python.probe"}, {"inputs", {{"image", "input.image"}}}},
          {{"id", "count"},
           {"op", "example.threshold_count"},
           {"params", {{"threshold", 240}, {"max_count", 0}}},
           {"inputs", {{"image", "probe.image"}}}}}}};
    const Json body = {{"content", flow}, {"image", {{"sample", sample["sample"]["id"]}}}};
    const Json tried =
        parsed(cli.Post("/api/v1/stations/top/flow/try", zhang, body.dump(), "application/json"));
    CHECK(tried.dump().find("\"wrote\":{\"type\":\"std::string\",\"value\":\"ok\"}") !=
          std::string::npos);
    CHECK(tried.dump().find("\"value\":3072.0") != std::string::npos);  // 10 反色成 245
    if (g_failures > 0) {
        std::cerr << python.dump() << "\n"
                  << tried.dump() << "\n"
                  << readAll(dir / "python" / ".log" / "_read.txt") << "\n"
                  << readAll(dir / "python" / ".log" / "probe.txt") << "\n";
    }
    // 工作目录只有系统、管理员和它自己能写。
    CHECK(fs::exists(dir / "python" / ".work" / "probe" / "note.txt"));
}
#endif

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
#if defined(OI_TEST_PYTHON)
    writePythonFiles(work_dir);
#endif
    const fs::path log_file = work_dir / fs::u8path("日志") / "oi_station.log";
    const int port = pickFreePort();
    CHECK(port > 0);

    // 1. --install-service 注册临时服务；第二次以 work_dir
    // 为当前目录传相对路径，验证覆盖更新不报错， 且写入 SCM
    // 服务命令行的是工位文件和日志文件的绝对路径（避免服务以 System32 为工作目录时失效）。
    std::vector<std::string> install_args = {
        "--install-service", "--service-name",   service_name, station_file.u8string(),
        "--plugins",         plugins_dir,        "--port",     std::to_string(port),
        "--log-file",        log_file.u8string()};
    std::vector<std::string> rel_install_args = {
        "--install-service", "--service-name",      service_name, "工位.json",
        "--plugins",         plugins_dir,           "--port",     std::to_string(port),
        "--log-file",        "日志\\oi_station.log"};
#if defined(OI_TEST_PYTHON)
    for (auto* args : {&install_args, &rel_install_args}) {
        args->insert(args->end(),
                     {"--python", OI_TEST_PYTHON, "--users", (work_dir / "users.json").u8string()});
    }
#endif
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
#if defined(OI_TEST_PYTHON)
    if (got_info) checkPython(cli, work_dir);
#endif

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
