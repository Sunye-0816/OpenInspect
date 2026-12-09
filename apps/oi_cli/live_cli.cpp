// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "live_cli.h"

#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <locale>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "image_io.h"
#include "live_runner.h"
#include "live_saver.h"
#include "oi/plugin_loader.h"
#include "oi/registry.h"
#include "oi/station.h"

namespace oi {
namespace cli {
namespace {

constexpr int kExitOk = 0;
constexpr int kExitError = 1;
constexpr std::int64_t kMaxCycles = 1000000000LL;
constexpr double kMaxDurationSec = 365.0 * 86400.0;
constexpr double kDefaultStatsIntervalSec = 10.0;
constexpr double kMaxStatsIntervalSec = 86400.0;

static_assert(std::atomic<bool>::is_always_lock_free, "SIGINT stop flag must be always lock-free");

std::atomic<bool> g_sigint_stop{false};

void handleSigInt(int /*signum*/) { g_sigint_stop.store(true, std::memory_order_relaxed); }

struct SigIntGuard {
    void (*prev_handler)(int) = SIG_DFL;

    SigIntGuard() {
        g_sigint_stop.store(false, std::memory_order_release);
        prev_handler = std::signal(SIGINT, &handleSigInt);
    }

    ~SigIntGuard() { std::signal(SIGINT, prev_handler); }
};

void printLiveUsage() {
    std::cerr
        << "usage:\n"
           "  oi_cli live <station.json> [--plugins <dir>] [--cycles <N>] [--duration <sec>]\n"
           "              [--stats-interval <sec>] [--quiet]\n";
}

bool parseIntInRange(const std::string& text, std::int64_t lo, std::int64_t hi, std::int64_t* out) {
    if (text.empty()) return false;
    std::int64_t v = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto res = std::from_chars(begin, end, v, 10);
    if (res.ec != std::errc() || res.ptr != end || v < lo || v > hi) return false;
    *out = v;
    return true;
}

bool parseDoubleInRange(const std::string& text, double lo, double hi, bool allow_lo, double* out) {
    if (text.empty()) return false;
    for (unsigned char c : text) {
        if (std::isspace(c) || c == 'x' || c == 'X') return false;
    }
    std::istringstream is(text);
    is.imbue(std::locale::classic());
    double v = 0.0;
    char trailing = '\0';
    if (!(is >> v) || (is >> trailing) || !std::isfinite(v)) return false;
    if (allow_lo ? (v < lo) : (v <= lo)) return false;
    if (v > hi) return false;
    *out = v;
    return true;
}

std::string fmtFixed(double v, int precision) {
    if (v == 0.0) v = 0.0;
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os.setf(std::ios::fixed);
    os.precision(precision);
    os << v;
    return os.str();
}

void writeLine(std::mutex& mu, std::ostream& os, const std::string& line) {
    std::lock_guard<std::mutex> lock(mu);
    os << line << "\n" << std::flush;
}

void printStatsBlock(std::mutex& print_mu, const char* label,
                     const std::vector<StationStatsSnapshot>& stats,
                     const std::vector<SaveCounts>& saves) {
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os << "stats (" << label << "):\n";
    for (std::size_t i = 0; i < stats.size(); ++i) {
        const StationStatsSnapshot& s = stats[i];
        const SaveCounts sc = i < saves.size() ? saves[i] : SaveCounts{};
        os << "  [" << s.station_id << "] " << fmtFixed(s.elapsed_sec, 1) << "s"
           << "  cycles=" << s.cycles << " (PASS=" << s.pass_count << " FAIL=" << s.fail_count
           << " NONE=" << s.none_count << " ERROR=" << s.error_count << ")"
           << "  rate=" << fmtFixed(s.rate_per_sec, 1) << "/s"
           << "  dropped=" << s.dropped_frames << "  reconnects=" << s.reconnect_count;
        if (s.camera_error_count > 0) {
            os << "  cam_err=" << s.camera_error_count;
        }
        os << "  saved=" << sc.saved << " (drop=" << sc.dropped << ")\n";
        if (s.timing_count > 0) {
            os << "        flow_ms: p50=" << fmtFixed(s.flow_ms.p50, 2)
               << " p95=" << fmtFixed(s.flow_ms.p95, 2) << " max=" << fmtFixed(s.flow_ms.max, 2)
               << "  latency_ms: p50=" << fmtFixed(s.latency_ms.p50, 2)
               << " p95=" << fmtFixed(s.latency_ms.p95, 2)
               << " max=" << fmtFixed(s.latency_ms.max, 2) << "\n";
        } else {
            os << "        flow_ms: -  latency_ms: -\n";
        }
    }
    std::lock_guard<std::mutex> lock(print_mu);
    std::cout << os.str() << std::flush;
}

void loadPlugins(const std::string& dir, Registry& registry) {
    PluginLoader loader;
    const auto failures = loader.loadDirectory(dir, registry);
    for (const auto& st : failures) {
        std::cerr << "[plugin error] " << st.message() << "\n";
    }
}

}  // namespace

int runLiveCommand(const std::vector<std::string>& args) {
    std::string station_path;
    std::string plugin_dir = "plugins";
    std::int64_t cycles = 0;
    double duration_sec = 0.0;
    double stats_interval_sec = kDefaultStatsIntervalSec;
    bool quiet = false;

    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "-h" || a == "--help") {
            printLiveUsage();
            return kExitOk;
        }
        const bool has_value = i + 1 < args.size();
        if (a == "--plugins" && has_value) {
            plugin_dir = args[++i];
        } else if (a == "--cycles" && has_value) {
            if (!parseIntInRange(args[++i], 1, kMaxCycles, &cycles)) {
                std::cerr << "error: --cycles must be an integer in [1, " << kMaxCycles << "]\n";
                return kExitError;
            }
        } else if (a == "--duration" && has_value) {
            if (!parseDoubleInRange(args[++i], 0.0, kMaxDurationSec, /*allow_lo=*/false,
                                    &duration_sec)) {
                std::cerr << "error: --duration must be a positive number of seconds\n";
                return kExitError;
            }
        } else if (a == "--stats-interval" && has_value) {
            if (!parseDoubleInRange(args[++i], 0.0, kMaxStatsIntervalSec, /*allow_lo=*/true,
                                    &stats_interval_sec)) {
                std::cerr << "error: --stats-interval must be a number in [0, "
                          << static_cast<int>(kMaxStatsIntervalSec) << "]\n";
                return kExitError;
            }
        } else if (a == "--quiet") {
            quiet = true;
        } else if (!a.empty() && a[0] == '-') {
            std::cerr << "error: unknown or incomplete option '" << a << "'\n";
            printLiveUsage();
            return kExitError;
        } else if (station_path.empty()) {
            station_path = a;
        } else {
            std::cerr << "error: unexpected extra argument '" << a << "'\n";
            printLiveUsage();
            return kExitError;
        }
    }

    if (station_path.empty()) {
        std::cerr << "error: station file path is required\n";
        printLiveUsage();
        return kExitError;
    }

    StationFile station_file;
    Status st = loadStationFile(station_path, &station_file);
    if (!st.ok()) {
        std::cerr << "error: " << st.message() << "\n";
        return kExitError;
    }

#if !defined(OI_CLI_WITH_OPENCV)
    for (const auto& cfg : station_file.stations) {
        if (cfg.save_when != SaveImagesWhen::kNever) {
            std::cerr << "error: station '" << cfg.id
                      << "': saving PNG images needs OpenCV; build with an -opencv or -camera "
                         "preset\n";
            return kExitError;
        }
    }
#endif

    std::mutex print_mu;
    LiveImageSaver saver;
    st = saver.init(station_file, &writeImage,
                    [&print_mu](const std::string& station_id, const std::string& msg) {
                        writeLine(print_mu, std::cerr,
                                  "[" + station_id + "] save image error: " + msg);
                    });
    if (!st.ok()) {
        std::cerr << "error: " << st.message() << "\n";
        return kExitError;
    }

    SigIntGuard sigint_guard;

    // Registry 声明在 LiveRunner 之前，保证生命周期长于 LiveRunner。
    Registry registry;
    loadPlugins(plugin_dir, registry);

    std::map<std::string, std::size_t> station_index_by_id;
    for (std::size_t i = 0; i < station_file.stations.size(); ++i) {
        station_index_by_id[station_file.stations[i].id] = i;
    }

    LiveCallbacks callbacks;
    callbacks.on_cycle = [&print_mu, &saver, &station_index_by_id, quiet](const CycleResult& r) {
        const auto it = station_index_by_id.find(r.station_id);
        if (it != station_index_by_id.end()) {
            saver.enqueue(it->second, r);
        }
        if (r.outcome == CycleOutcome::kError) {
            writeLine(print_mu, std::cout,
                      "[" + r.station_id + "] #" + std::to_string(r.seq) + " frame " +
                          std::to_string(r.frame_id) + " ERROR " + r.error_message);
        } else if (!quiet) {
            writeLine(print_mu, std::cout,
                      "[" + r.station_id + "] #" + std::to_string(r.seq) + " frame " +
                          std::to_string(r.frame_id) + " " + outcomeLabel(r.outcome) + " flow " +
                          fmtFixed(r.flow_ms, 1) + " ms latency " + fmtFixed(r.latency_ms, 1) +
                          " ms");
        }
    };
    callbacks.on_camera_event = [&print_mu](const CameraEvent& ev) {
        switch (ev.kind) {
            case CameraEventKind::kWaiting:
                writeLine(print_mu, std::cout,
                          "[" + ev.station_id + "] waiting for camera: " + ev.message);
                break;
            case CameraEventKind::kConnected:
                writeLine(print_mu, std::cout,
                          "[" + ev.station_id + "] " +
                              (ev.is_reconnect ? "camera reconnected" : "camera connected"));
                break;
            case CameraEventKind::kDisconnected:
                writeLine(print_mu, std::cout,
                          "[" + ev.station_id + "] camera disconnected: " + ev.message);
                break;
            case CameraEventKind::kReconnectError:
                writeLine(print_mu, std::cout,
                          "[" + ev.station_id + "] camera reconnect error: " + ev.message);
                break;
        }
    };

    LiveRunOptions run_opts;
    run_opts.max_cycles = static_cast<std::uint64_t>(cycles);

    LiveRunner runner;
    st = runner.init(station_file, registry, std::move(callbacks), run_opts);
    if (!st.ok()) {
        saver.stop();
        std::cerr << "error: " << st.message() << "\n";
        return kExitError;
    }

    if (g_sigint_stop.load(std::memory_order_acquire)) {
        runner.requestStop();
    }
    st = runner.start();
    if (!st.ok()) {
        saver.stop();
        std::cerr << "error: " << st.message() << "\n";
        return kExitError;
    }

    using SteadyClock = std::chrono::steady_clock;
    const auto run_start = SteadyClock::now();
    const bool has_duration = duration_sec > 0.0;
    const auto duration_deadline =
        run_start + std::chrono::milliseconds(static_cast<std::int64_t>(duration_sec * 1000.0));
    const bool has_stats_interval = stats_interval_sec > 0.0;
    const auto stats_interval =
        std::chrono::milliseconds(static_cast<std::int64_t>(stats_interval_sec * 1000.0));
    auto next_stats = run_start + stats_interval;

    while (!runner.allFinished()) {
        if (g_sigint_stop.load(std::memory_order_acquire)) {
            runner.requestStop();
        }
        const auto now = SteadyClock::now();
        if (has_duration && now >= duration_deadline) {
            runner.requestStop();
        }
        if (has_stats_interval && !runner.stopRequested() && now >= next_stats) {
            printStatsBlock(print_mu, "interval", runner.takeIntervalStats(),
                            saver.takeIntervalCounts());
            next_stats = SteadyClock::now() + stats_interval;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    runner.wait();
    // 停止时把存图队列里的图片全部写完再输出全程统计与退出。
    saver.stop();
    printStatsBlock(print_mu, "total", runner.totalStats(), saver.totalCounts());
    return kExitOk;
}

}  // namespace cli
}  // namespace oi
