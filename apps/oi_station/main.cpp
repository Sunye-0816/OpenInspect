// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_station：检测服务（任务 022），接口见 docs/api/service-api.md。
//
//   oi_station <工位文件> --plugins <插件目录> [--listen <地址>] [--port <端口>]
//              [--users <账号文件>] [--data-dir <数据目录>] [--ui-dir <界面目录>]
//              [--training-tools <训练工具目录>] [--python <Python 解释器>]
//              [--allow-host <主机名>]... [--allow-origin <来源>]... [--keep-frames <帧数>]
//              [--auto-start] [--check]
//   oi_station --users <账号文件> --add-user <名字> --role <角色>     （另有 --set-password、
//              --set-role、--remove-user、--list-users，见 account_cli.h）
//
// 第一种是服务（接口见 docs/api/service-api.md，用法见 ARCHITECTURE.md 的“检测服务 oi_station”）。
// 默认只监听 127.0.0.1，端口 8640；监听别的地址（让别的电脑连）时必须给有账号的账号文件。
// --ui-dir 界面的文件，不在 /api/ 下的路径从这里给。--training-tools 安装程序带的训练工具，有它才能
// 在界面里装训练环境（training_setup.h）。--python 用这个解释器跑 Python 算子，不写时用程序旁边
// python/runtime/ 里的，没有就不能用（开发时用）。--allow-host 另外允许的 Host 头主机名（比如
// 工控机的计算机名），--allow-origin 另外允许连 WebSocket 的页面来源（比如开发时跑在别的端口上的
// 界面），都可以写多次。--keep-frames 每个工位留着最近几帧给界面放大看原图（默认 4）。
// --auto-start 服务启动以后马上开始运行，开始失败时服务照常运行，可以改好以后再开始。--check 启动
// 以后自己请求一次服务信息，打印出来就停止（给测试和装好以后的检查用）。Ctrl+C 或 SIGTERM 停止
// （先停止运行）。
// 第二种是管账号：改完账号文件就退出，密码从标准输入读。
// 两种都往数据目录里的审计日志 audit.jsonl 写：数据目录默认是工位文件（管账号时是账号文件）旁边的
// oi_station_data。
// 退出码：0 正常（--check 时是检查通过），1 出错。
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "account_cli.h"
#include "audit_log.h"
#include "console_input.h"
#include "image_file.h"
#include "oi/plugin_loader.h"
#include "oi/registry.h"
#include "oi/station.h"
#include "python_library.h"
#include "self_check.h"
#include "station_log.h"
#include "station_server.h"
#include "windows_service.h"

namespace {

namespace fs = std::filesystem;

constexpr int kExitOk = 0;
constexpr int kExitError = 1;
constexpr int kDefaultPort = 8640;
constexpr char kDefaultDataDirName[] = "oi_station_data";
constexpr int kDefaultKeepFrames = 4;
constexpr int kMaxKeepFrames = 64;

void printUsage() {
    std::cerr
        << "usage:\n"
           "  oi_station <station.json> --plugins <dir> [--listen <address>] [--port <port>]\n"
           "             [--users <file>] [--data-dir <dir>] [--ui-dir <dir>]\n"
           "             [--training-tools <dir>] [--python <interpreter>]\n"
           "             [--allow-host <name>]... [--allow-origin <origin>]...\n"
           "             [--keep-frames <n>] [--log-file <path>] [--auto-start] [--check]\n"
           "             [--service] [--service-name <name>]\n"
           "  oi_station --install-service [--service-name <name>] <station.json> --plugins <dir> "
           "...\n"
           "  oi_station --uninstall-service [--service-name <name>]\n"
           "  oi_station --users <file> --add-user <name> --role <role>\n"
           "  oi_station --users <file> --set-password <name>\n"
           "  oi_station --users <file> --set-role <name> --role <role>\n"
           "  oi_station --users <file> --remove-user <name>\n"
           "  oi_station --users <file> --list-users\n"
           "\n"
           "  --listen      address to listen on, default 127.0.0.1. Any other address (e.g.\n"
           "                0.0.0.0) lets other computers connect and needs --users with at\n"
           "                least one account\n"
           "  --port        TCP port, default 8640 (0 picks a free port)\n"
           "  --users       users file. The service reads it for login; --add-user creates it.\n"
           "                Passwords are read from standard input, at least 8 characters\n"
           "  --data-dir    directory of the audit log audit.jsonl, default oi_station_data\n"
           "                next to the station file (next to the users file when changing\n"
           "                accounts)\n"
           "  --ui-dir      directory of the user interface (index.html and its files). Paths\n"
           "                outside /api/ are served from it without login\n"
           "  --training-tools directory of the training tools (oi_tools and uv). With uv in it "
           "an\n"
           "                administrator can install the training environment from the user\n"
           "                interface\n"
           "  --python      run Python operators with this interpreter instead of the one in\n"
           "                python/runtime next to the program (for development, needs numpy)\n"
           "  --allow-host  extra host name accepted in the Host header, e.g. the computer "
           "name\n"
           "  --allow-origin extra page origin allowed to open the WebSocket, e.g.\n"
           "                http://localhost:5173 for a user interface under development\n"
           "  --keep-frames recent frames kept per station for zooming in, default 4 (0..64).\n"
           "                Kept frames stay in memory; with drivers that hand out their own\n"
           "                buffers the camera's buffer_count must be larger\n"
           "  --log-file    write logs to this file (UTF-8 path) with millisecond timestamps;\n"
           "                rotates at 10 MiB and keeps at most 10 files\n"
           "  --auto-start  start the run right after the service starts\n"
           "  --check       start, request the service information once, print it and stop\n"
           "                (for tests and for checking an installation)\n"
           "  --service     run as a Windows service (started by the Service Control Manager)\n"
           "  --install-service   register or update the Windows service with the given startup\n"
           "                      arguments (Administrator required)\n"
           "  --uninstall-service stop if running and remove the Windows service (Administrator\n"
           "                      required)\n"
           "  --service-name      Windows service name, default OpenInspect\n"
           "  --role        viewer, engineer or admin\n";
}

enum class ServiceMode { kNone, kRunService, kInstall, kUninstall };

struct Options {
    bool help = false;
    std::string station_file;
    std::string plugin_dir;
    std::string listen = "127.0.0.1";
    int port = kDefaultPort;
    std::vector<std::string> allowed_hosts;
    std::vector<std::string> allowed_origins;
    std::string users_file;
    std::string data_dir;        // 空表示用默认的
    std::string ui_dir;          // 空表示没有界面
    std::string training_tools;  // 空表示没有训练工具
    std::string python;          // 空表示用装好的
    std::string log_file;        // 空表示写标准错误 / 标准输出
    int keep_frames = kDefaultKeepFrames;
    bool auto_start = false;
    bool check = false;
    ServiceMode service_mode = ServiceMode::kNone;
    std::string service_name = oi::station::kDefaultServiceName;
    bool has_service_name = false;
    // --install-service 时原样写进 Windows 服务命令行的启动参数（不含安装与服务名选项）。
    std::vector<std::string> service_startup_args;
    // 管账号的命令（有 --add-user 等时）。
    bool account_mode = false;
    oi::station::AccountCommand account;
};

// 管账号的命令和它们要不要 --role。
struct AccountOption {
    const char* flag;
    oi::station::AccountAction action;
    bool takes_name;
    bool needs_role;
};

constexpr AccountOption kAccountOptions[] = {
    {"--add-user", oi::station::AccountAction::kAdd, true, true},
    {"--set-password", oi::station::AccountAction::kSetPassword, true, false},
    {"--set-role", oi::station::AccountAction::kSetRole, true, true},
    {"--remove-user", oi::station::AccountAction::kRemove, true, false},
    {"--list-users", oi::station::AccountAction::kList, false, false},
};

const AccountOption* findAccountOption(const std::string& flag) {
    for (const auto& option : kAccountOptions) {
        if (flag == option.flag) return &option;
    }
    return nullptr;
}

// UTF-8 路径换成绝对路径；换不了（几乎不会）时照原样用。
fs::path absolutePath(const std::string& utf8_path) {
    if (utf8_path.empty()) return {};
    std::error_code ec;
    const fs::path path = fs::absolute(fs::u8path(utf8_path), ec);
    return ec ? fs::u8path(utf8_path) : path.lexically_normal();
}

// 十进制整数，在 min_value~max_value 之间。
bool parseIntInRange(const std::string& text, int min_value, int max_value, int* out) {
    int value = 0;
    const char* end = text.data() + text.size();
    const auto r = std::from_chars(text.data(), end, value);
    if (r.ec != std::errc() || r.ptr != end || value < min_value || value > max_value) return false;
    *out = value;
    return true;
}

bool parseArgs(const std::vector<std::string>& args, Options* opts, std::string* error) {
    std::vector<std::string> positional;
    bool has_plugins = false;
    std::string service_flag;  // 见到的第一个只给服务用的选项
    const AccountOption* account_option = nullptr;
    bool has_role = false;
    auto setMode = [&](ServiceMode mode, const char* flag) -> bool {
        if (opts->service_mode != ServiceMode::kNone) {
            *error = std::string(flag) +
                     " cannot be combined with --service, --install-service or --uninstall-service";
            return false;
        }
        opts->service_mode = mode;
        return true;
    };
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        const bool has_value = i + 1 < args.size();
        const AccountOption* found = findAccountOption(a);
        if (a == "-h" || a == "--help") {
            opts->help = true;
            return true;
        } else if (a == "--service") {
            if (!setMode(ServiceMode::kRunService, "--service")) return false;
            if (service_flag.empty()) service_flag = a;
        } else if (a == "--install-service") {
            if (!setMode(ServiceMode::kInstall, "--install-service")) return false;
            if (service_flag.empty()) service_flag = a;
        } else if (a == "--uninstall-service") {
            if (!setMode(ServiceMode::kUninstall, "--uninstall-service")) return false;
            if (service_flag.empty()) service_flag = a;
        } else if (a == "--service-name" && has_value) {
            opts->service_name = args[++i];
            opts->has_service_name = true;
            if (!oi::station::isValidServiceName(opts->service_name)) {
                *error =
                    "--service-name must be 1..256 characters without slashes or control chars";
                return false;
            }
            if (service_flag.empty()) service_flag = a;
        } else if (found != nullptr && (has_value || !found->takes_name)) {
            if (account_option != nullptr) {
                *error =
                    "only one of --add-user, --set-password, --set-role, --remove-user and "
                    "--list-users at a time";
                return false;
            }
            account_option = found;
            if (found->takes_name) opts->account.name = args[++i];
        } else if (a == "--users" && has_value) {
            opts->users_file = args[++i];
            opts->service_startup_args.push_back(a);
            opts->service_startup_args.push_back(absolutePath(opts->users_file).u8string());
        } else if (a == "--data-dir" && has_value) {
            opts->data_dir = args[++i];
            opts->service_startup_args.push_back(a);
            opts->service_startup_args.push_back(absolutePath(opts->data_dir).u8string());
        } else if (a == "--role" && has_value) {
            if (!oi::station::parseRole(args[++i], &opts->account.role)) {
                *error = "--role must be viewer, engineer or admin";
                return false;
            }
            has_role = true;
        } else if (a == "--plugins" && has_value) {
            opts->plugin_dir = args[++i];
            opts->service_startup_args.push_back(a);
            opts->service_startup_args.push_back(absolutePath(opts->plugin_dir).u8string());
            has_plugins = true;
            if (service_flag.empty()) service_flag = a;
        } else if (a == "--listen" && has_value) {
            opts->listen = args[++i];
            opts->service_startup_args.push_back(a);
            opts->service_startup_args.push_back(opts->listen);
            if (service_flag.empty()) service_flag = a;
        } else if (a == "--port" && has_value) {
            if (service_flag.empty()) service_flag = a;
            const std::string val = args[++i];
            if (!parseIntInRange(val, 0, 65535, &opts->port)) {
                *error = "--port must be an integer 0..65535";
                return false;
            }
            opts->service_startup_args.push_back(a);
            opts->service_startup_args.push_back(val);
        } else if (a == "--allow-host" && has_value) {
            const std::string name = args[++i];
            if (name.empty() || name.find_first_of(" :/[]") != std::string::npos) {
                *error = "--allow-host needs a host name without port, e.g. LINE1-PC";
                return false;
            }
            opts->allowed_hosts.push_back(name);
            opts->service_startup_args.push_back(a);
            opts->service_startup_args.push_back(name);
            if (service_flag.empty()) service_flag = a;
        } else if (a == "--allow-origin" && has_value) {
            const std::string origin = args[++i];
            if (origin.compare(0, 7, "http://") != 0 && origin.compare(0, 8, "https://") != 0) {
                *error = "--allow-origin needs a full origin, e.g. http://localhost:5173";
                return false;
            }
            opts->allowed_origins.push_back(origin);
            opts->service_startup_args.push_back(a);
            opts->service_startup_args.push_back(origin);
            if (service_flag.empty()) service_flag = a;
        } else if (a == "--keep-frames" && has_value) {
            if (service_flag.empty()) service_flag = a;
            const std::string val = args[++i];
            if (!parseIntInRange(val, 0, kMaxKeepFrames, &opts->keep_frames)) {
                *error = "--keep-frames must be an integer 0.." + std::to_string(kMaxKeepFrames);
                return false;
            }
            opts->service_startup_args.push_back(a);
            opts->service_startup_args.push_back(val);
        } else if (a == "--auto-start") {
            opts->auto_start = true;
            opts->service_startup_args.push_back(a);
            if (service_flag.empty()) service_flag = a;
        } else if (a == "--ui-dir" && has_value) {
            opts->ui_dir = args[++i];
            opts->service_startup_args.push_back(a);
            opts->service_startup_args.push_back(absolutePath(opts->ui_dir).u8string());
            if (service_flag.empty()) service_flag = a;
        } else if (a == "--training-tools" && has_value) {
            opts->training_tools = args[++i];
            opts->service_startup_args.push_back(a);
            opts->service_startup_args.push_back(absolutePath(opts->training_tools).u8string());
            if (service_flag.empty()) service_flag = a;
        } else if (a == "--python" && has_value) {
            opts->python = args[++i];
            opts->service_startup_args.push_back(a);
            opts->service_startup_args.push_back(absolutePath(opts->python).u8string());
            if (service_flag.empty()) service_flag = a;
        } else if (a == "--log-file" && has_value) {
            opts->log_file = args[++i];
            if (opts->log_file.empty()) {
                *error = "--log-file must not be empty";
                return false;
            }
            opts->service_startup_args.push_back(a);
            opts->service_startup_args.push_back(absolutePath(opts->log_file).u8string());
            if (service_flag.empty()) service_flag = a;
        } else if (a == "--check") {
            opts->check = true;
            if (service_flag.empty()) service_flag = a;
        } else if (!a.empty() && a[0] == '-') {
            *error = "unknown option or missing value: " + a;
            return false;
        } else {
            positional.push_back(a);
            opts->service_startup_args.push_back(absolutePath(a).u8string());
        }
    }

    if (account_option != nullptr) {
        if (!positional.empty()) {
            *error = std::string(account_option->flag) + " does not take a station file";
            return false;
        }
        if (!service_flag.empty()) {
            *error = std::string(account_option->flag) + " cannot be combined with " + service_flag;
            return false;
        }
        if (opts->users_file.empty()) {
            *error = std::string(account_option->flag) + " needs --users <file>";
            return false;
        }
        if (account_option->needs_role != has_role) {
            *error = std::string(account_option->flag) +
                     (has_role ? " does not take --role" : " needs --role <viewer|engineer|admin>");
            return false;
        }
        opts->account_mode = true;
        opts->account.action = account_option->action;
        opts->account.users_file = opts->users_file;
        return true;
    }
    if (has_role) {
        *error = "--role is only used with --add-user and --set-role";
        return false;
    }
    if (opts->service_mode == ServiceMode::kUninstall) {
        if (!opts->service_startup_args.empty() || opts->check) {
            *error = "--uninstall-service only accepts --service-name <name>";
            return false;
        }
        return true;
    }
    if (opts->has_service_name && opts->service_mode == ServiceMode::kNone) {
        *error =
            "--service-name is only used with --service, --install-service or --uninstall-service";
        return false;
    }
    if (opts->check && opts->service_mode != ServiceMode::kNone) {
        *error = "--check cannot be combined with Windows service options";
        return false;
    }
    if (positional.size() != 1) {
        *error = "expected exactly one station file";
        return false;
    }
    if (!has_plugins) {
        *error = "--plugins <dir> is required";
        return false;
    }
    if (opts->check && opts->auto_start) {
        *error = "--check cannot be combined with --auto-start";
        return false;
    }
    opts->station_file = positional[0];
    return true;
}

static_assert(std::atomic<bool>::is_always_lock_free, "stop signal flag must be always lock-free");
std::atomic<bool> g_stop_signal{false};

void handleStopSignal(int signum) {
    g_stop_signal.store(true, std::memory_order_relaxed);
    // 第二次 Ctrl+C 直接按默认方式结束进程。
    std::signal(signum, SIG_DFL);
}

// 数据目录：给了 --data-dir 就用它，否则是文件 beside 旁边的 oi_station_data。
std::string dataDirFor(const Options& opts, const fs::path& beside) {
    const fs::path dir = opts.data_dir.empty() ? beside.parent_path() / kDefaultDataDirName
                                               : absolutePath(opts.data_dir);
    return dir.u8string();
}

// --check：像别的客户端一样请求一次服务信息，打印出来，停止服务。
int runCheck(oi::station::StationServer& server, const std::string& host) {
    std::string info;
    const oi::Status st =
        oi::station::requestServiceInfo(oi::station::selfCheckAddress(host), server.port(), &info);
    server.stop();
    if (!st.ok()) {
        oi::station::logError("error: check failed: " + st.message());
        return kExitError;
    }
    std::cout << info << "\ncheck passed" << std::endl;
    return kExitOk;
}

int runAccountMode(const Options& opts) {
    oi::station::AccountCommandOptions options;
    options.read_password = &oi::station::readPasswordLine;
    options.confirm_password = oi::station::stdinIsTerminal();
    oi::station::AuditRecord change;
    const oi::Status st = oi::station::runAccountCommand(opts.account, options, std::cout, &change);
    if (!st.ok()) {
        std::cerr << "error: " << st.message() << "\n";
        return kExitError;
    }
    if (!change.action.empty()) {
        // 账号文件已经改好了，审计日志写不了只提醒，不算失败。
        oi::station::AuditLog audit(dataDirFor(opts, absolutePath(opts.account.users_file)));
        const oi::Status audit_st = audit.append(change);
        if (!audit_st.ok()) std::cerr << "warning: " << audit_st.message() << "\n";
    }
    return kExitOk;
}

struct StationRuntime {
    oi::Registry registry;
    oi::PluginLoader loader;
    std::unique_ptr<oi::station::StationServer> server;
};

// 启动检测服务（控制台模式与 Windows 服务模式共用）：读工位文件、加载插件、起 HTTP 服务，
// 带了 --auto-start 时开始运行。失败时记日志并返回非 OK。
oi::Status startStation(const Options& opts, StationRuntime* runtime, std::string* resolved_host) {
    const std::string host = opts.listen == "localhost" ? "127.0.0.1" : opts.listen;
    if (resolved_host != nullptr) *resolved_host = host;

    std::error_code ec;
    const fs::path station_path = fs::absolute(fs::u8path(opts.station_file), ec);
    if (ec || !fs::is_regular_file(station_path, ec)) {
        const std::string msg = "station file not found: " + opts.station_file;
        oi::station::logError("error: " + msg);
        return oi::Status(oi::StatusCode::kNotFound, msg);
    }
    // 格式不对也照样启动，以后可以在界面上改好（任务 022 的第三步）。
    oi::StationFile station_file;
    const oi::Status load_st = oi::loadStationFile(station_path.u8string(), &station_file);
    if (!load_st.ok()) oi::station::logError("warning: " + load_st.message());

    for (const auto& failure : runtime->loader.loadDirectory(opts.plugin_dir, runtime->registry)) {
        oi::station::logError("[plugin error] " + failure.message());
    }

    oi::station::StationServerOptions server_options;
    server_options.station_file = station_path.u8string();
    server_options.allowed_hosts = opts.allowed_hosts;
    server_options.allowed_origins = opts.allowed_origins;
    if (!opts.users_file.empty())
        server_options.users_file = absolutePath(opts.users_file).u8string();
    server_options.data_dir = dataDirFor(opts, station_path);
    if (!opts.ui_dir.empty()) server_options.ui_dir = absolutePath(opts.ui_dir).u8string();
    if (!opts.training_tools.empty()) {
        const oi::Status tools_st = oi::station::loadTrainingTools(
            absolutePath(opts.training_tools).u8string(), &server_options.training_tools);
        // 训练用不了不影响检测。
        if (!tools_st.ok()) oi::station::logError("training tools: " + tools_st.message());
    }
    server_options.python_home = oi::python::installedHome();
    if (!opts.python.empty()) {
        server_options.python_interpreter = absolutePath(opts.python).u8string();
    }
    server_options.acceleration = oi::station::findAccelerationPlugin(opts.plugin_dir);
    server_options.keep_frames = static_cast<std::size_t>(opts.keep_frames);
    if (oi::station::canSaveImages()) server_options.write_image = &oi::station::saveImageFile;
    const std::string ui_dir = server_options.ui_dir;
    const std::string data_dir = server_options.data_dir;
    runtime->server =
        std::make_unique<oi::station::StationServer>(runtime->registry, std::move(server_options));
    const oi::Status start_st = runtime->server->start(host, opts.port);
    if (!start_st.ok()) {
        oi::station::logError("error: " + start_st.message());
        runtime->server.reset();
        return start_st;
    }

    const std::string url_host = host.find(':') != std::string::npos ? "[" + host + "]" : host;
    const std::string base_url =
        "http://" + url_host + ":" + std::to_string(runtime->server->port());
    const bool show_ctrl_c = !opts.check && opts.service_mode == ServiceMode::kNone;
    oi::station::logInfo(std::string("oi_station ") + OI_STATION_VERSION + " listening on " +
                         base_url + "/api/v1/info" + (show_ctrl_c ? " (Ctrl+C to stop)" : ""));
    if (!ui_dir.empty()) {
        oi::station::logInfo("user interface: " + base_url + "/ (files in " + ui_dir + ")");
    }
    oi::station::logInfo("audit log: " + (fs::u8path(data_dir) / "audit.jsonl").u8string());

    if (!opts.check && opts.auto_start) {
        oi::station::logInfo("starting the run...");
        const oi::Status run_st = runtime->server->startRun();
        if (run_st.ok()) {
            oi::station::logInfo("running");
        } else {
            // 服务照常运行：改好工位文件或者接好相机以后，可以从界面或接口再开始。
            oi::station::logError("error: cannot start the run: " + run_st.message());
        }
    }
    return oi::Status::Ok();
}

void stopStation(StationRuntime* runtime) {
    if (runtime->server) {
        runtime->server->stop();
        runtime->server.reset();
    }
    oi::station::logInfo("oi_station stopped");
}

}  // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    Options opts;
    std::string error;
    if (!parseArgs(args, &opts, &error)) {
        std::cerr << "error: " << error << "\n";
        printUsage();
        return kExitError;
    }
    if (opts.help) {
        printUsage();
        return kExitOk;
    }
    if (opts.account_mode) return runAccountMode(opts);
    if (opts.service_mode == ServiceMode::kInstall) {
        const oi::Status st =
            oi::station::installWindowsService(opts.service_name, opts.service_startup_args);
        if (!st.ok()) {
            std::cerr << "error: " << st.message() << "\n";
            return kExitError;
        }
        std::cout << "service '" << opts.service_name << "' installed\n";
        return kExitOk;
    }
    if (opts.service_mode == ServiceMode::kUninstall) {
        const oi::Status st = oi::station::uninstallWindowsService(opts.service_name);
        if (st.code() == oi::StatusCode::kNotFound) {
            // 卸载程序重复运行或服务已被用户删掉时视为正常情况，退出 0。
            std::cout << st.message() << "\n";
            return kExitOk;
        }
        if (!st.ok()) {
            std::cerr << "error: " << st.message() << "\n";
            return kExitError;
        }
        std::cout << "service '" << opts.service_name << "' uninstalled\n";
        return kExitOk;
    }

    struct LogFileGuard {
        ~LogFileGuard() { oi::station::closeStationLogFile(); }
    } log_guard;
    if (!opts.log_file.empty()) {
        const oi::Status log_st =
            oi::station::openStationLogFile(absolutePath(opts.log_file).u8string());
        if (!log_st.ok()) {
            std::cerr << "error: " << log_st.message() << "\n";
            return kExitError;
        }
    }

    StationRuntime runtime;
    if (opts.service_mode == ServiceMode::kRunService) {
        g_stop_signal.store(false);
        bool start_logged = false;
        const oi::Status st = oi::station::runWindowsService(
            opts.service_name,
            [&] {
                const oi::Status s = startStation(opts, &runtime, nullptr);
                if (!s.ok()) {
                    start_logged = true;
                    oi::station::closeStationLogFile();
                }
                return s;
            },
            [&] {
                stopStation(&runtime);
                // 报 SERVICE_STOPPED 前关掉日志文件，避免服务刚停下时日志句柄仍被占用。
                oi::station::closeStationLogFile();
            },
            &g_stop_signal);
        if (!st.ok()) {
            if (!start_logged) oi::station::logError("error: " + st.message());
            return kExitError;
        }
        return kExitOk;
    }

    std::string host;
    if (!startStation(opts, &runtime, &host).ok()) return kExitError;
    if (opts.check) return runCheck(*runtime.server, host);

    g_stop_signal.store(false);
    std::signal(SIGINT, &handleStopSignal);
    std::signal(SIGTERM, &handleStopSignal);
    while (!g_stop_signal.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    stopStation(&runtime);
    return kExitOk;
}
