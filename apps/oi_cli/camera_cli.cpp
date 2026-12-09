// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "camera_cli.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <locale>
#include <memory>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "image_io.h"
#include "oi/camera.h"
#include "oi/plugin_loader.h"
#include "oi/registry.h"

namespace oi {
namespace cli {
namespace {

constexpr int kExitOk = 0;
constexpr int kExitError = 1;
constexpr std::int64_t kMaxGrabCount = 1000000;
constexpr std::int64_t kMaxTimeoutMs = 3600000;
constexpr std::int64_t kDefaultTimeoutMs = 5000;

void printCamerasUsage() {
    std::cerr << "usage:\n"
                 "  oi_cli cameras [--plugins <dir>]\n";
}

void printGrabUsage() {
    std::cerr << "usage:\n"
                 "  oi_cli grab --driver <driver> --camera <id-or-ip> "
                 "[--feature <name>=<value>]...\n"
                 "              [--count <N>] [--trigger software] [--timeout <ms>] "
                 "--out <dir> [--plugins <dir>]\n";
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

std::string orDash(const std::string& s) { return s.empty() ? "-" : s; }

#if defined(OI_CLI_WITH_OPENCV)
std::string fmtFixed(double v, int precision) {
    if (v == 0.0) v = 0.0;
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os.setf(std::ios::fixed);
    os.precision(precision);
    os << v;
    return os.str();
}

const char* depthName(PixelDepth d) {
    switch (d) {
        case PixelDepth::kU8:
            return "U8";
        case PixelDepth::kU16:
            return "U16";
        case PixelDepth::kF32:
            return "F32";
    }
    return "?";
}

// 计算相邻两帧之间的丢帧数（兼容 GigE Vision 1.x 的 16 位帧号 65535 -> 1 回绕）。
// 任一帧号为 0 表示相机不提供帧号，不计丢帧。
std::uint64_t countDroppedFrames(std::uint64_t prev_id, std::uint64_t curr_id) {
    if (prev_id == 0 || curr_id == 0) return 0;
    if (curr_id > prev_id) return curr_id - prev_id - 1;
    if (prev_id <= 65535 && curr_id < prev_id) {
        return (65535 - prev_id) + curr_id - 1;
    }
    return 0;
}
#endif

std::vector<Status> loadPlugins(const std::string& dir, Registry& registry) {
    PluginLoader loader;
    auto failures = loader.loadDirectory(dir, registry);
    for (const auto& st : failures) {
        std::cerr << "[plugin error] " << st.message() << "\n";
    }
    return failures;
}

}  // namespace

int runCamerasCommand(const std::vector<std::string>& args) {
    std::string plugin_dir = "plugins";
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "-h" || a == "--help") {
            printCamerasUsage();
            return kExitOk;
        }
        if (a == "--plugins" && i + 1 < args.size()) {
            plugin_dir = args[++i];
        } else {
            std::cerr << "error: unknown or incomplete option '" << a << "'\n";
            printCamerasUsage();
            return kExitError;
        }
    }

    Registry registry;
    const auto failures = loadPlugins(plugin_dir, registry);
    const auto drivers = registry.listCameraDrivers();
    if (drivers.empty()) {
        if (!failures.empty()) {
            std::cerr << "error: failed to load camera driver plugins from '" << plugin_dir
                      << "'\n";
            return kExitError;
        }
        std::cout << "no camera drivers registered\n";
        return kExitOk;
    }

    bool had_error = false;
    for (const auto& info : drivers) {
        std::unique_ptr<ICameraDriver> driver;
        const Status create_st = registry.createCameraDriver(info.name, &driver);
        const bool avail = create_st.ok() && driver != nullptr;
        std::cout << info.name << "  " << info.version << "  "
                  << (avail ? "available" : "unavailable") << "  [" << info.license << "]";
        if (!info.summary.empty()) std::cout << "  " << info.summary;
        std::cout << "\n";

        if (!avail) {
            if (create_st.code() != StatusCode::kUnavailable) {
                std::cerr << "error: " << info.name << ": " << create_st.message() << "\n";
                had_error = true;
            }
            continue;
        }

        std::vector<CameraDeviceInfo> devices;
        const Status enum_st = driver->enumerate(&devices);
        if (!enum_st.ok()) {
            std::cerr << "error: " << info.name << ": enumerate failed: " << enum_st.message()
                      << "\n";
            had_error = true;
            continue;
        }
        if (devices.empty()) {
            std::cout << "  (no cameras found)\n";
            continue;
        }
        for (const auto& dev : devices) {
            std::cout << "  id=" << orDash(dev.id) << "  vendor=" << orDash(dev.vendor)
                      << "  model=" << orDash(dev.model) << "  serial=" << orDash(dev.serial)
                      << "  transport=" << orDash(dev.transport)
                      << "  address=" << orDash(dev.address) << "\n";
        }
    }
    return had_error ? kExitError : kExitOk;
}

int runGrabCommand(const std::vector<std::string>& args) {
    std::string driver_name;
    std::string camera_id;
    std::string out_dir;
    std::string plugin_dir = "plugins";
    std::string trigger_mode;
    std::int64_t count = 1;
    std::int64_t timeout_ms = kDefaultTimeoutMs;
    std::vector<std::pair<std::string, std::string>> features;

    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "-h" || a == "--help") {
            printGrabUsage();
            return kExitOk;
        }
        const bool has_value = i + 1 < args.size();
        if (a == "--driver" && has_value) {
            driver_name = args[++i];
        } else if (a == "--camera" && has_value) {
            camera_id = args[++i];
        } else if (a == "--feature" && has_value) {
            const std::string& kv = args[++i];
            const std::size_t eq = kv.find('=');
            if (eq == std::string::npos || eq == 0) {
                std::cerr << "error: --feature expects <name>=<value>, got '" << kv << "'\n";
                return kExitError;
            }
            features.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
        } else if (a == "--count" && has_value) {
            if (!parseIntInRange(args[++i], 1, kMaxGrabCount, &count)) {
                std::cerr << "error: --count must be an integer in [1, " << kMaxGrabCount << "]\n";
                return kExitError;
            }
        } else if (a == "--trigger" && has_value) {
            trigger_mode = args[++i];
            if (trigger_mode != "software") {
                std::cerr << "error: --trigger only supports \"software\", got '" << trigger_mode
                          << "'\n";
                return kExitError;
            }
        } else if (a == "--timeout" && has_value) {
            if (!parseIntInRange(args[++i], 0, kMaxTimeoutMs, &timeout_ms)) {
                std::cerr << "error: --timeout must be an integer in [0, " << kMaxTimeoutMs
                          << "]\n";
                return kExitError;
            }
        } else if (a == "--out" && has_value) {
            out_dir = args[++i];
        } else if (a == "--plugins" && has_value) {
            plugin_dir = args[++i];
        } else {
            std::cerr << "error: unknown or incomplete option '" << a << "'\n";
            printGrabUsage();
            return kExitError;
        }
    }

    if (driver_name.empty() || camera_id.empty() || out_dir.empty()) {
        std::cerr << "error: --driver, --camera, and --out are required\n";
        printGrabUsage();
        return kExitError;
    }

#if !defined(OI_CLI_WITH_OPENCV)
    std::cerr << "error: oi_cli grab needs OpenCV to write PNG files; build with an -opencv or "
                 "-camera preset\n";
    return kExitError;
#else
    namespace fs = std::filesystem;
    const fs::path out_path = fs::u8path(out_dir);
    std::error_code ec;
    if (fs::exists(out_path, ec) && !ec && !fs::is_directory(out_path, ec)) {
        std::cerr << "error: --out path exists and is not a directory: " << out_dir << "\n";
        return kExitError;
    }
    fs::create_directories(out_path, ec);
    if (ec) {
        std::cerr << "error: cannot create output directory '" << out_dir << "': " << ec.message()
                  << "\n";
        return kExitError;
    }

    Registry registry;
    loadPlugins(plugin_dir, registry);

    std::unique_ptr<ICameraDriver> driver;
    Status st = registry.createCameraDriver(driver_name, &driver);
    if (!st.ok()) {
        std::cerr << "error: " << st.message() << "\n";
        return kExitError;
    }

    CameraOpenSpec spec;
    spec.id = camera_id;
    std::unique_ptr<ICamera> camera;
    st = driver->open(spec, &camera);
    if (!st.ok()) {
        std::cerr << "error: " << st.message() << "\n";
        return kExitError;
    }

    bool user_set_trigger_mode = false;
    bool user_set_trigger_source = false;
    for (const auto& kv : features) {
        st = camera->setFeature(kv.first, kv.second);
        if (!st.ok()) {
            std::cerr << "error: setFeature(" << kv.first << "=" << kv.second
                      << "): " << st.message() << "\n";
            return kExitError;
        }
        if (kv.first == "TriggerMode") user_set_trigger_mode = true;
        if (kv.first == "TriggerSource") user_set_trigger_source = true;
    }

    const bool software_trigger = (trigger_mode == "software");
    if (software_trigger) {
        if (!user_set_trigger_mode) {
            st = camera->setFeature("TriggerMode", "On");
            if (!st.ok()) {
                std::cerr << "error: setFeature(TriggerMode=On): " << st.message() << "\n";
                return kExitError;
            }
        }
        if (!user_set_trigger_source) {
            st = camera->setFeature("TriggerSource", "Software");
            if (!st.ok()) {
                std::cerr << "error: setFeature(TriggerSource=Software): " << st.message() << "\n";
                return kExitError;
            }
        }
    }

    st = camera->start();
    if (!st.ok()) {
        std::cerr << "error: start failed: " << st.message() << "\n";
        return kExitError;
    }

    std::uint64_t prev_frame_id = 0;
    std::int64_t prev_ts_ns = 0;
    std::uint64_t dropped = 0;
    Frame frame;

    for (std::int64_t i = 0; i < count; ++i) {
        if (software_trigger) {
            st = camera->executeCommand("TriggerSoftware");
            if (!st.ok()) {
                camera->stop();
                std::cerr << "error: TriggerSoftware failed: " << st.message() << "\n";
                return kExitError;
            }
        }

        st = camera->grab(static_cast<int>(timeout_ms), &frame);
        if (!st.ok()) {
            camera->stop();
            std::cerr << "error: grab failed on frame " << (i + 1) << "/" << count << ": "
                      << st.message() << "\n";
            return kExitError;
        }

        const fs::path file_path = out_path / ("frame_" + std::to_string(frame.frame_id) + ".png");
        const std::string file_utf8 = file_path.u8string();
        st = writeImage(file_utf8, frame.image);
        if (!st.ok()) {
            camera->stop();
            std::cerr << "error: " << st.message() << "\n";
            return kExitError;
        }

        std::string interval = "-";
        if (i > 0) {
            const double dt_ms = static_cast<double>(frame.image.timestamp_ns - prev_ts_ns) / 1e6;
            interval = fmtFixed(dt_ms, 2) + " ms";
            dropped += countDroppedFrames(prev_frame_id, frame.frame_id);
        }
        prev_frame_id = frame.frame_id;
        prev_ts_ns = frame.image.timestamp_ns;

        std::cout << "frame " << frame.frame_id << ": " << frame.image.width << "x"
                  << frame.image.height << ", " << frame.image.channels << " channel(s), "
                  << depthName(frame.image.depth) << ", interval=" << interval
                  << ", saved=" << file_utf8 << "\n";
    }

    camera->stop();
    std::cout << "grabbed " << count << " frame(s), dropped: " << dropped << "\n";
    return kExitOk;
#endif
}

}  // namespace cli
}  // namespace oi
