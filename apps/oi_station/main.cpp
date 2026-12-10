// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_station：检测服务（任务 022），接口见 docs/api/service-api.md。
//
//   oi_station <工位文件> --plugins <插件目录> [--listen <地址>] [--port <端口>]
//              [--allow-host <主机名>]...
//
// 现在提供服务信息、注册表和相机列表。还没有登录，所以只能监听本机地址（默认 127.0.0.1，
// 端口默认 8640）。--allow-host 另外允许的 Host 头主机名（比如工控机的计算机名），可以写多次。
// Ctrl+C 或 SIGTERM 停止。退出码：0 正常停止，1 出错。
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "http_rules.h"
#include "oi/plugin_loader.h"
#include "oi/registry.h"
#include "oi/station.h"
#include "station_server.h"

namespace {

namespace fs = std::filesystem;

constexpr int kExitOk = 0;
constexpr int kExitError = 1;
constexpr int kDefaultPort = 8640;

void printUsage() {
    std::cerr
        << "usage:\n"
           "  oi_station <station.json> --plugins <dir> [--listen <address>] [--port <port>]\n"
           "             [--allow-host <name>]...\n"
           "\n"
           "  --listen      address to listen on, default 127.0.0.1 (loopback only for now)\n"
           "  --port        TCP port, default 8640 (0 picks a free port)\n"
           "  --allow-host  extra host name accepted in the Host header, e.g. the computer "
           "name\n";
}

struct Options {
    bool help = false;
    std::string station_file;
    std::string plugin_dir;
    std::string listen = "127.0.0.1";
    int port = kDefaultPort;
    std::vector<std::string> allowed_hosts;
};

bool parsePort(const std::string& text, int* out) {
    int value = 0;
    const char* end = text.data() + text.size();
    const auto r = std::from_chars(text.data(), end, value);
    if (r.ec != std::errc() || r.ptr != end || value < 0 || value > 65535) return false;
    *out = value;
    return true;
}

bool parseArgs(const std::vector<std::string>& args, Options* opts, std::string* error) {
    std::vector<std::string> positional;
    bool has_plugins = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        const bool has_value = i + 1 < args.size();
        if (a == "-h" || a == "--help") {
            opts->help = true;
            return true;
        } else if (a == "--plugins" && has_value) {
            opts->plugin_dir = args[++i];
            has_plugins = true;
        } else if (a == "--listen" && has_value) {
            opts->listen = args[++i];
        } else if (a == "--port" && has_value) {
            if (!parsePort(args[++i], &opts->port)) {
                *error = "--port must be an integer 0..65535";
                return false;
            }
        } else if (a == "--allow-host" && has_value) {
            const std::string name = args[++i];
            if (name.empty() || name.find_first_of(" :/[]") != std::string::npos) {
                *error = "--allow-host needs a host name without port, e.g. LINE1-PC";
                return false;
            }
            opts->allowed_hosts.push_back(name);
        } else if (!a.empty() && a[0] == '-') {
            *error = "unknown option or missing value: " + a;
            return false;
        } else {
            positional.push_back(a);
        }
    }
    if (positional.size() != 1) {
        *error = "expected exactly one station file";
        return false;
    }
    if (!has_plugins) {
        *error = "--plugins <dir> is required";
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

    // 还没有登录功能：别的电脑来的请求没法分权限，所以只能监听本机（docs/api/service-api.md 第 2
    // 节）。
    const std::string host = opts.listen == "localhost" ? "127.0.0.1" : opts.listen;
    if (!oi::station::isLoopbackAddress(host)) {
        std::cerr << "error: --listen " << opts.listen
                  << ": only loopback addresses (127.0.0.1, ::1) are supported until accounts and "
                     "login are added\n";
        return kExitError;
    }

    std::error_code ec;
    const fs::path station_path = fs::absolute(fs::u8path(opts.station_file), ec);
    if (ec || !fs::is_regular_file(station_path, ec)) {
        std::cerr << "error: station file not found: " << opts.station_file << "\n";
        return kExitError;
    }
    // 格式不对也照样启动，以后可以在界面上改好（任务 022 的第三步）。
    oi::StationFile station_file;
    const oi::Status load_st = oi::loadStationFile(station_path.u8string(), &station_file);
    if (!load_st.ok()) std::cerr << "warning: " << load_st.message() << "\n";

    oi::Registry registry;
    oi::PluginLoader loader;
    for (const auto& failure : loader.loadDirectory(opts.plugin_dir, registry)) {
        std::cerr << "[plugin error] " << failure.message() << "\n";
    }

    oi::station::StationServerOptions server_options;
    server_options.station_file = station_path.u8string();
    server_options.allowed_hosts = opts.allowed_hosts;
    oi::station::StationServer server(registry, server_options);
    const oi::Status start_st = server.start(host, opts.port);
    if (!start_st.ok()) {
        std::cerr << "error: " << start_st.message() << "\n";
        return kExitError;
    }

    const std::string url_host = host.find(':') != std::string::npos ? "[" + host + "]" : host;
    std::cout << "oi_station " << OI_STATION_VERSION << " listening on http://" << url_host << ":"
              << server.port() << "/api/v1/info (Ctrl+C to stop)" << std::endl;

    g_stop_signal.store(false);
    std::signal(SIGINT, &handleStopSignal);
    std::signal(SIGTERM, &handleStopSignal);
    while (!g_stop_signal.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    server.stop();
    std::cout << "oi_station stopped" << std::endl;
    return kExitOk;
}
