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
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "image_io.h"
#include "live_printer.h"
#include "live_runner.h"
#include "live_saver.h"
#include "oi/plugin_loader.h"
#include "oi/registry.h"
#include "oi/station.h"
#include "python_cli.h"

namespace oi {
namespace cli {
namespace {

constexpr int kExitOk = 0;
constexpr int kExitError = 1;
constexpr std::int64_t kMaxCycles = 1000000000LL;
constexpr double kMaxDurationSec = 365.0 * 86400.0;
constexpr double kDefaultStatsIntervalSec = 10.0;
constexpr double kMaxStatsIntervalSec = 86400.0;

static_assert(std::atomic<bool>::is_always_lock_free, "stop signal flag must be always lock-free");

std::atomic<bool> g_stop_signal{false};

void handleStopSignal(int signum) {
    g_stop_signal.store(true, std::memory_order_relaxed);
    // 恢复成默认处理，使 macOS/Linux 上第二次 Ctrl+C / SIGTERM 也能立刻强制退出（与 Windows
    // 一致）。
    std::signal(signum, SIG_DFL);
}

struct StopSignalGuard {
    void (*prev_sigint)(int) = SIG_DFL;
    void (*prev_sigterm)(int) = SIG_DFL;

    StopSignalGuard() {
        g_stop_signal.store(false, std::memory_order_release);
        prev_sigint = std::signal(SIGINT, &handleStopSignal);
        prev_sigterm = std::signal(SIGTERM, &handleStopSignal);
    }

    ~StopSignalGuard() {
        if (prev_sigint != SIG_ERR) std::signal(SIGINT, prev_sigint);
        if (prev_sigterm != SIG_ERR) std::signal(SIGTERM, prev_sigterm);
    }
};

void printLiveUsage() {
    std::cerr
        << "usage:\n"
           "  oi_cli live <station.json> [--plugins <dir>] [--cycles <N>] [--duration <sec>]\n"
           "              [--stats-interval <sec>] [--quiet]\n"
           "              [--python-dir <dir>] [--python <interpreter>]\n";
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

std::string formatStatsBlock(const char* label, const std::vector<StationStatsSnapshot>& stats,
                             const std::vector<SaveCounts>& saves,
                             std::uint64_t console_lines_dropped) {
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
        if (s.multi) os << "  missed=" << s.missed_triggers;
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
    if (console_lines_dropped > 0) {
        os << "  console lines dropped: " << console_lines_dropped << "\n";
    }
    return os.str();
}

void loadPlugins(const std::string& dir, Registry& registry, LivePrinter& printer) {
    PluginLoader loader;
    const auto failures = loader.loadDirectory(dir, registry);
    for (const auto& st : failures) {
        printer.printBlock("[plugin error] " + st.message() + "\n", /*to_stderr=*/true);
    }
}

}  // namespace

int runLiveCommand(const std::vector<std::string>& args) {
    std::string station_path;
    std::string plugin_dir = "plugins";
    PythonArgs python;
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
        } else if (parsePythonArg(args, &i, &python)) {
            continue;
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

    // 生命周期顺序：printer > saver > runner，保证退出时先停 runner，再停 saver，最后停 printer。
    LivePrinter printer([](bool to_stderr, const std::string& text) {
        std::ostream& os = to_stderr ? std::cerr : std::cout;
        os << text << std::flush;
    });

    LiveImageSaver saver;
    st = saver.init(station_file, &writeImage,
                    [&printer](const std::string& station_id, const std::string& msg) {
                        printer.printLine("[" + station_id + "] save image error: " + msg,
                                          /*to_stderr=*/true);
                    });
    if (!st.ok()) {
        printer.printBlock("error: " + st.message() + "\n", /*to_stderr=*/true);
        printer.stop();
        return kExitError;
    }

    StopSignalGuard signal_guard;

    // Registry 声明在 LiveRunner 之前，保证生命周期长于 LiveRunner。
    Registry registry;
    loadPlugins(plugin_dir, registry, printer);
    loadPythonOperators(python, station_path, &registry, [&printer](const std::string& line) {
        printer.printBlock(line + "\n", /*to_stderr=*/true);
    });

    std::map<std::string, std::size_t> station_index_by_id;
    for (std::size_t i = 0; i < station_file.stations.size(); ++i) {
        station_index_by_id[station_file.stations[i].id] = i;
    }

    LiveCallbacks callbacks;
    callbacks.on_cycle = [&printer, &saver, &station_index_by_id, quiet](const CycleResult& r) {
        const auto it = station_index_by_id.find(r.station_id);
        if (it != station_index_by_id.end()) {
            saver.enqueue(it->second, r);
        }
        if (r.outcome == CycleOutcome::kError) {
            printer.printLine("[" + r.station_id + "] #" + std::to_string(r.seq) + " frame " +
                              std::to_string(r.frame_id) + " ERROR " + r.error_message);
        } else if (!quiet) {
            printer.printLine("[" + r.station_id + "] #" + std::to_string(r.seq) + " frame " +
                              std::to_string(r.frame_id) + " " + outcomeLabel(r.outcome) +
                              " flow " + fmtFixed(r.flow_ms, 1) + " ms latency " +
                              fmtFixed(r.latency_ms, 1) + " ms");
        }
    };
    callbacks.on_camera_event = [&printer](const CameraEvent& ev) {
        const auto name = ev.input.empty() ? ev.station_id : ev.station_id + "/" + ev.input;
        switch (ev.kind) {
            case CameraEventKind::kWaiting:
                printer.printLine("[" + name + "] waiting for camera: " + ev.message);
                break;
            case CameraEventKind::kConnected:
                printer.printLine("[" + name + "] " +
                                  (ev.is_reconnect ? "camera reconnected" : "camera connected"));
                break;
            case CameraEventKind::kDisconnected:
                printer.printLine("[" + name + "] camera disconnected: " + ev.message);
                break;
            case CameraEventKind::kReconnectError:
                printer.printLine("[" + name + "] camera reconnect error: " + ev.message);
                break;
        }
    };

    callbacks.on_pairing_log = [&printer](const std::string& line) { printer.printLine(line); };
    LiveRunOptions run_opts;
    run_opts.max_cycles = static_cast<std::uint64_t>(cycles);

    LiveRunner runner;
    st = runner.init(station_file, registry, std::move(callbacks), run_opts);
    if (!st.ok()) {
        saver.stop();
        printer.printBlock("error: " + st.message() + "\n", /*to_stderr=*/true);
        printer.stop();
        return kExitError;
    }

    bool stop_notice_printed = false;
    auto checkStopSignal = [&]() {
        if (g_stop_signal.load(std::memory_order_acquire)) {
            if (!stop_notice_printed) {
                stop_notice_printed = true;
                std::signal(SIGINT, SIG_DFL);
                std::signal(SIGTERM, SIG_DFL);
                printer.printBlock("stopping (press Ctrl+C again to force quit)\n");
            }
            runner.requestStop();
        }
    };

    checkStopSignal();
    st = runner.start();
    if (!st.ok()) {
        saver.stop();
        printer.printBlock("error: " + st.message() + "\n", /*to_stderr=*/true);
        printer.stop();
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
        checkStopSignal();
        const auto now = SteadyClock::now();
        if (has_duration && now >= duration_deadline) {
            runner.requestStop();
        }
        if (has_stats_interval && !runner.stopRequested() && now >= next_stats) {
            printer.printBlock(formatStatsBlock("interval", runner.takeIntervalStats(),
                                                saver.takeIntervalCounts(),
                                                printer.takeIntervalDropped()));
            next_stats = SteadyClock::now() + stats_interval;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    runner.wait();
    const std::size_t pending_images = saver.pendingCount();
    if (pending_images > 0) {
        printer.printBlock("writing " + std::to_string(pending_images) + " queued image(s)...\n");
    }
    // 停止时先写完存图队列，再输出全程统计，最后停打印器确保全部输出落盘。
    saver.stop();
    printer.printBlock(formatStatsBlock("total", runner.totalStats(), saver.totalCounts(),
                                        printer.totalDropped()));
    printer.stop();
    return kExitOk;
}

}  // namespace cli
}  // namespace oi
