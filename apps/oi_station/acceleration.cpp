// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "acceleration.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <system_error>
#include <thread>
#include <utility>

#include "config_files.h"
#include "file_write.h"
#include "named_dirs.h"
#include "oi/platform.h"
#include "sha256.h"
#include "station_log.h"
#include "time_text.h"
#include "zip_file.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

constexpr char kSettingsFile[] = "acceleration.json";
constexpr char kFormat[] = "openinspect.acceleration";
constexpr char kRootDir[] = "acceleration";
constexpr char kLicenseName[] = "NVIDIA TensorRT for RTX License Agreement (2025-04-21)";
constexpr char kLicenseUrl[] =
    "https://developer.download.nvidia.com/licenses/"
    "NVIDIA_TensorRT_RTX_License_%2821Apr2025%29.pdf";
// 运行库是 CUDA 12.9 的，驱动最低版本见 docs/tasks/033-tensorrt-backend.md。
#if defined(_WIN32)
constexpr double kMinDriver = 576.57;
#else
constexpr double kMinDriver = 575.51;
#endif
constexpr std::chrono::seconds kGpuMaxAge{10};
// 解开以后大约是下载的几倍。
constexpr std::uint64_t kDiskPerDownload = 3;

std::string gpuProblem(const GpuInfo& gpu) {
    if (std::atof(gpu.driver.c_str()) < kMinDriver) return "driver_too_old";
    const long architecture = std::lround(gpu.compute * 10);  // 8.6 是 86；0 是没问到
    if (architecture > 0 && architecture != tensorrt::kTuring &&
        architecture < tensorrt::kFirstAmpere) {
        return "not_supported";
    }
    return "";
}

Json emptySettings() {
    return {{"format", kFormat},
            {"version", 1},
            {"enabled", false},
            {"runtime", nullptr},
            {"passed", nullptr}};
}

bool validSettings(const Json& j) {
    if (!j.is_object() || j.value("format", Json()) != kFormat || j.value("version", Json()) != 1 ||
        !j.contains("enabled") || !j["enabled"].is_boolean() || !j.contains("runtime") ||
        !j.contains("passed")) {
        return false;
    }
    const Json& runtime = j["runtime"];
    if (runtime.is_null()) return true;
    if (!runtime.is_object() || !runtime.contains("files") || !runtime["files"].is_array()) {
        return false;
    }
    for (const char* key : {"version", "dir", "installed_by", "installed_at"}) {
        if (!runtime.contains(key) || !runtime[key].is_string()) return false;
    }
    return std::all_of(runtime["files"].begin(), runtime["files"].end(), [](const Json& file) {
        return file.is_object() && file.contains("name") && file["name"].is_string() &&
               file.contains("size_bytes") && file["size_bytes"].is_number_unsigned() &&
               file.contains("sha256") && file["sha256"].is_string();
    });
}

std::uint64_t directoryBytes(const std::string& dir) {
    std::uint64_t bytes = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(fs::u8path(dir), ec), end; !ec && it != end;
         it.increment(ec)) {
        std::error_code file_ec;
        const auto size = it->is_regular_file(file_ec) ? it->file_size(file_ec) : 0;
        if (!file_ec) bytes += size;
    }
    return bytes;
}

std::string baseName(const std::string& zip_name) {
    return zip_name.substr(zip_name.rfind('/') + 1);
}

}  // namespace

RuntimePackage defaultRuntimePackage() {
    RuntimePackage p;
#if defined(_WIN32) && defined(_M_X64)
    p.version = "1.8.2.18";
    p.file = "tensorrt_rtx_cu12_libs-1.8.2.18-py3-none-win_amd64.whl";
    p.sha256 = "c067bbc1b64a94e67e28d249e6c37055cf7e98a4868cbd87005ff54a9d75022a";
    p.size_bytes = 76448160;
    p.libraries = {"tensorrt_rtx_1_8.dll", "tensorrt_onnxparser_rtx_1_8.dll"};
    p.path = "51/af/854ea7a7cf4b65743c1128afbafacee4a48409981a49b91f6325f39e9929/" + p.file;
#elif defined(__linux__) && defined(__x86_64__)
    p.version = "1.8.2.18";
    p.file = "tensorrt_rtx_cu12_libs-1.8.2.18-py3-none-manylinux_2_28_x86_64.whl";
    p.sha256 = "eab002155ae31a3e6ea372af4aa1e0eea961a8d33e340e53e42b90471b0f11b1";
    p.size_bytes = 89219679;
    p.libraries = {"libtensorrt_rtx.so.1", "libtensorrt_onnxparser_rtx.so.1"};
    p.path = "bc/a0/7c8f42e71fee5b126e7abccaa95dde9609cdfd6944efe598b9571fc25d23/" + p.file;
#endif
    return p;
}

AccelerationPlugin findAccelerationPlugin(const std::string& plugin_dir) {
#if defined(_WIN32)
    constexpr char kFile[] = "oi_plugin_infer_tensorrt.dll";
#elif defined(__APPLE__)
    constexpr char kFile[] = "oi_plugin_infer_tensorrt.dylib";
#else
    constexpr char kFile[] = "oi_plugin_infer_tensorrt.so";
#endif
    AccelerationPlugin plugin;
    void* library = nullptr;
    if (!loadLibrary((fs::u8path(plugin_dir) / kFile).u8string(), &library).ok()) return plugin;
    const auto configure =
        reinterpret_cast<tensorrt::ConfigureFn>(findSymbol(library, tensorrt::kConfigureSymbol));
    const auto probe =
        reinterpret_cast<tensorrt::ProbeFn>(findSymbol(library, tensorrt::kProbeSymbol));
    if (configure == nullptr || probe == nullptr) return plugin;
    plugin.configure = [configure](const tensorrt::Settings& settings) { configure(&settings); };
    plugin.probe = probe;
    return plugin;
}

// 某一时刻的样子。
struct Acceleration::Snapshot {
    std::string state;
    Status error;  // state 为 "broken" 时的原因
    GpuInfo gpu;   // problem 是对显卡加速来说的
    Json settings;
    bool check_needed = true;
};

Acceleration::Acceleration(AccelerationOptions options)
    : options_(std::move(options)), settings_(emptySettings()) {}

std::string Acceleration::runtimeDir(const Json& runtime) const {
    return (fs::u8path(options_.data_dir) / kRootDir /
            fs::u8path(runtime["dir"].get<std::string>()))
        .u8string();
}

std::string Acceleration::cacheDir() const {
    return (fs::u8path(options_.data_dir) / "cache" / "tensorrt").u8string();
}

void Acceleration::start() {
    if (options_.data_dir.empty() || !options_.plugin.configure) return;
    const fs::path data_dir = fs::u8path(options_.data_dir);
    ConfigText text;
    const Status read = readConfigText((data_dir / kSettingsFile).u8string(), &text);
    if (read.ok()) {
        Json settings = Json::parse(text.bytes, nullptr, false);
        if (validSettings(settings)) {
            std::lock_guard<std::mutex> lock(mutex_);
            settings_ = std::move(settings);
        } else {
            logError("[acceleration] " + text.path + " is damaged, GPU acceleration is off");
        }
    } else if (read.code() != StatusCode::kNotFound) {
        logError("[acceleration] " + read.message());
    }
    if (read.ok() || read.code() == StatusCode::kNotFound) {
        // 上次没删掉的（Windows 上加载着的动态库）、装到一半的。
        const Json& runtime = settings_["runtime"];
        const std::string used = runtime.is_null() ? "" : runtime["dir"].get<std::string>();
        std::vector<fs::path> unused;
        std::error_code ec;
        for (fs::directory_iterator it(data_dir / kRootDir, ec), end; !ec && it != end;
             it.increment(ec)) {
            if (it->path().filename().u8string() != used) unused.push_back(it->path());
        }
        for (const auto& path : unused) fs::remove_all(path, ec);
    }
    if (settings_["enabled"] == true && !settings_["runtime"].is_null()) {
        const Status st = verify(settings_["runtime"]);
        if (!st.ok()) logError("[acceleration] " + st.message());
        std::lock_guard<std::mutex> lock(mutex_);
        damaged_ = st;
    }
    configurePlugin();
}

// 大小对得上就当作没变：每次都读一遍要一两秒，服务启动和显卡检查时才全部核对。
Status Acceleration::verify(const Json& runtime) const {
    for (const auto& file : runtime["files"]) {
        const fs::path path =
            fs::u8path(runtimeDir(runtime)) / fs::u8path(file["name"].get<std::string>());
        std::string sha256;
        const Status st = fileSha256(path.u8string(), &sha256);
        if (!st.ok()) return st;
        if (sha256 != file["sha256"]) {
            return Status(StatusCode::kInternal, path.u8string() + " has changed");
        }
    }
    return Status::Ok();
}

void Acceleration::refreshGpu(std::chrono::seconds max_age) {
    std::lock_guard<std::mutex> querying(gpu_mutex_);
    const auto now = std::chrono::steady_clock::now();
    if (gpu_known_ && now - gpu_checked_ < max_age) return;
    GpuInfo best;
    for (GpuInfo& gpu : options_.find_gpus(options_.data_dir)) {
        gpu.problem = gpuProblem(gpu);
        const bool better = best.name.empty() || (!best.problem.empty() && gpu.problem.empty());
        if (better) best = std::move(gpu);
    }
    gpu_known_ = true;
    gpu_checked_ = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);
    gpu_ = std::move(best);
}

Acceleration::Snapshot Acceleration::snapshot() {
    Snapshot s;
    s.state = "unavailable";
    if (options_.data_dir.empty() || !options_.plugin.configure || options_.package.version.empty())
        return s;
    refreshGpu(kGpuMaxAge);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        s.gpu = gpu_;
        s.settings = settings_;
        s.error = damaged_;
    }
    const Json& runtime = s.settings["runtime"];
    if (!runtime.is_null() && s.error.ok()) {
        for (const auto& file : runtime["files"]) {
            const fs::path path =
                fs::u8path(runtimeDir(runtime)) / fs::u8path(file["name"].get<std::string>());
            std::error_code ec;
            const auto size = fs::file_size(path, ec);
            if (ec || size != file["size_bytes"].get<std::uint64_t>()) {
                s.error = Status(StatusCode::kInternal,
                                 path.u8string() + (ec ? " is missing" : " has changed"));
                break;
            }
        }
    }
    const Json now = {{"gpu", s.gpu.name},
                      {"driver", s.gpu.driver},
                      {"runtime", runtime.is_null() ? Json(nullptr) : runtime["version"]}};
    s.check_needed = s.settings["passed"] != now;
    if (s.gpu.name.empty() || !s.gpu.problem.empty()) {
        s.state = "no_gpu";
    } else if (runtime.is_null()) {
        s.state = "not_installed";
    } else if (runtime["version"] != options_.package.version) {
        s.state = "outdated";
    } else if (!s.error.ok()) {
        s.state = "broken";
    } else {
        s.state = s.settings["enabled"] == true ? "on" : "off";
    }
    return s;
}

std::string Acceleration::state() { return snapshot().state; }

std::string Acceleration::gpuName() {
    const Snapshot s = snapshot();
    return s.gpu.problem.empty() ? s.gpu.name : "";
}

Json Acceleration::toJson() {
    const Snapshot s = snapshot();
    Json j;
    j["state"] = s.state;
    j["error"] = s.state == "broken" ? Json{{"code", statusCodeName(s.error.code())},
                                            {"message", s.error.message()}}
                                     : Json(nullptr);
    j["gpu"] = nullptr;
    j["runtime"] = nullptr;
    j["package"] = nullptr;
    j["check_needed"] = s.check_needed;
    j["cache_bytes"] = 0;
    if (s.state == "unavailable") return j;
    if (!s.gpu.name.empty()) {
        j["gpu"] = {{"name", s.gpu.name},
                    {"driver", s.gpu.driver},
                    {"problem", s.gpu.problem.empty() ? Json(nullptr) : Json(s.gpu.problem)}};
    }
    const Json& runtime = s.settings["runtime"];
    if (!runtime.is_null()) {
        for (const char* key : {"version", "installed_by", "installed_at"}) {
            j["runtime"][key] = runtime[key];
        }
    }
    const RuntimePackage& p = options_.package;
    // 镜像的地址同 python/oi_tools/training_env.py 的 SOURCES。
    j["package"] = {
        {"version", p.version},
        {"file", p.file},
        {"size_bytes", p.size_bytes},
        {"sha256", p.sha256},
        {"urls", Json::array({{{"source", "official"},
                               {"url", "https://files.pythonhosted.org/packages/" + p.path}},
                              {{"source", "china"},
                               {"url", "https://mirrors.aliyun.com/pypi/packages/" + p.path}}})},
        {"license", {{"name", kLicenseName}, {"url", kLicenseUrl}}}};
    j["cache_bytes"] = directoryBytes(cacheDir());
    return j;
}

void Acceleration::configurePlugin() {
    if (!options_.plugin.configure) return;
    Json current;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        current = settings_;
    }
    tensorrt::Settings settings;
    if (!current["runtime"].is_null()) {
        settings.runtime_dir = runtimeDir(current["runtime"]);
        settings.cache_dir = cacheDir();
    }
    // 关着时不去查显卡：驱动坏了时要等十几秒。
    settings.enabled = current["enabled"] == true && state() == "on";
    options_.plugin.configure(settings);
}

bool Acceleration::prepareRun() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (settings_["enabled"] != true) return false;
    }
    refreshGpu(std::chrono::seconds(0));
    configurePlugin();
    return true;
}

void Acceleration::waitForGpu(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (bool waited = false;; waited = true) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (settings_["enabled"] != true) return;
        }
        refreshGpu(std::chrono::seconds(0));
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!gpu_.name.empty()) return;
        }
        if (!waited) logInfo("[acceleration] no NVIDIA GPU yet, waiting for the driver");
        const auto left = deadline - std::chrono::steady_clock::now();
        if (left <= left.zero()) {
            logError("[acceleration] no NVIDIA GPU found, running on the CPU");
            return;
        }
        std::this_thread::sleep_for(
            std::min<std::chrono::steady_clock::duration>(left, std::chrono::seconds(1)));
    }
}

std::string Acceleration::checkGpu(GpuInfo* gpu) {
    refreshGpu(std::chrono::seconds(0));
    std::lock_guard<std::mutex> lock(mutex_);
    *gpu = gpu_;
    return gpu_.name.empty() ? "no_gpu" : gpu_.problem;
}

Status Acceleration::checkRuntime(const std::string& cache_dir, std::string* version,
                                  std::string* reason) {
    const Json runtime = snapshot().settings["runtime"];
    if (runtime.is_null() || runtime["version"] != options_.package.version) {
        *reason = tensorrt::kRuntimeMissing;
        return Status(StatusCode::kFailedPrecondition,
                      "the runtime " + options_.package.version + " is not installed");
    }
    const Status st = verify(runtime);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        damaged_ = st;
    }
    if (!st.ok()) {
        *reason = tensorrt::kRuntimeBroken;
        return st;
    }
    tensorrt::Settings settings;
    settings.enabled = true;
    settings.runtime_dir = runtimeDir(runtime);
    settings.cache_dir = cache_dir;
    options_.plugin.configure(settings);
    tensorrt::Probe probe;
    options_.plugin.probe(&probe);
    *reason = probe.reason;
    *version = probe.runtime_version;
    return probe.reason.empty() ? st : Status(StatusCode::kUnavailable, probe.message);
}

void Acceleration::endCheck(bool passed, const std::string& cache_dir) {
    std::error_code ec;
    if (passed) {
        const fs::path to = fs::u8path(cacheDir());
        fs::create_directories(to, ec);
        std::vector<fs::path> files;
        for (fs::directory_iterator it(fs::u8path(cache_dir), ec), end; !ec && it != end;
             it.increment(ec)) {
            files.push_back(it->path());
        }
        for (const auto& file : files) renameWithRetry(file, to / file.filename(), ec);

        Json settings = snapshot().settings;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            settings["passed"] = {{"gpu", gpu_.name},
                                  {"driver", gpu_.driver},
                                  {"runtime", settings["runtime"]["version"]}};
        }
        const Status st = save(settings);
        if (!st.ok()) logError("[acceleration] " + st.message());
    }
    fs::remove_all(fs::u8path(cache_dir), ec);
    configurePlugin();
}

Status Acceleration::save(const Json& settings) {
    const Status st = replaceFileDurably((fs::u8path(options_.data_dir) / kSettingsFile).u8string(),
                                         configFileText(settings));
    if (!st.ok()) return st;
    std::lock_guard<std::mutex> lock(mutex_);
    settings_ = settings;
    return st;
}

Status Acceleration::setEnabled(bool enabled, bool* changed, std::string* reason) {
    *changed = false;
    reason->clear();
    Snapshot s = snapshot();
    if (enabled && s.state != "off" && s.state != "on") {
        *reason = "acceleration_unavailable";
        return Status(StatusCode::kFailedPrecondition,
                      "GPU acceleration cannot be switched on now (" + s.state + ")");
    }
    if (enabled && s.check_needed) {
        *reason = "check_needed";
        return Status(StatusCode::kFailedPrecondition,
                      "run the GPU check with a model before switching GPU acceleration on");
    }
    if (s.state == "unavailable" || s.settings["enabled"] == enabled) return Status::Ok();
    s.settings["enabled"] = enabled;
    const Status st = save(s.settings);
    if (!st.ok()) return st;
    *changed = true;
    configurePlugin();
    return st;
}

Status Acceleration::unpack(const std::string& wheel, const std::string& dir, Json* files) const {
    std::vector<ZipEntry> entries;
    Status st = listZip(wheel, &entries);
    if (!st.ok()) return st;
    std::vector<std::string> wanted = options_.package.libraries;
    wanted.push_back("LICENSE.txt");
    *files = Json::array();
    for (const std::string& name : wanted) {
        const auto it = std::find_if(entries.begin(), entries.end(), [&name](const ZipEntry& e) {
            return baseName(e.name) == name;
        });
        if (it == entries.end()) {
            return Status(StatusCode::kInvalidArgument, "the file does not contain " + name);
        }
        FileWriter file;
        Sha256 hash;
        st = file.open((fs::u8path(dir) / fs::u8path(name)).u8string());
        if (st.ok()) {
            st = extractZipEntry(wheel, *it, [&](const char* data, std::size_t size) {
                hash.update(data, size);
                return file.write(data, size);
            });
        }
        if (st.ok()) st = file.finish();
        if (!st.ok()) return st;
        files->push_back({{"name", name}, {"size_bytes", it->size}, {"sha256", hash.finish()}});
    }
    return st;
}

Status Acceleration::install(const std::string& upload_id, const std::string& user,
                             std::string* reason) {
    reason->clear();
    const Snapshot before = snapshot();
    if (before.state == "unavailable") {
        *reason = "acceleration_unavailable";
        return Status(StatusCode::kFailedPrecondition,
                      "GPU acceleration is not part of this installation");
    }
    Upload upload;
    if (!options_.uploads->find(upload_id, &upload)) {
        *reason = "upload_not_found";
        return Status(StatusCode::kNotFound, "the upload is not kept, upload the file again");
    }
    std::string sha256;
    Status st = fileSha256(upload.path, &sha256);
    if (!st.ok()) return st;
    if (sha256 != options_.package.sha256) {
        *reason = "bad_runtime";
        return Status(StatusCode::kInvalidArgument, "this is not " + options_.package.file);
    }
    if (options_.free_bytes(options_.data_dir) <
        upload.size_bytes * kDiskPerDownload + options_.keep_free_bytes) {
        *reason = "disk_full";
        return Status(StatusCode::kFailedPrecondition, "not enough free disk space");
    }

    const fs::path root = fs::u8path(options_.data_dir) / kRootDir;
    std::error_code ec;
    fs::create_directories(root, ec);
    if (ec) return Status(StatusCode::kInternal, "cannot create " + root.u8string());
    // 服务会加载里面的动态库，所以只有管理员能写。
    const fs::path unpacked = temporaryDir(root);
    st = createProtectedDir(unpacked.u8string());
    Json files;
    if (st.ok()) st = unpack(upload.path, unpacked.u8string(), &files);
    std::string dir = options_.package.version;
    for (int n = 2; fs::exists(fs::symlink_status(root / fs::u8path(dir), ec)); ++n) {
        dir = options_.package.version + "-" + std::to_string(n);
    }
    if (st.ok()) {
        renameWithRetry(unpacked, root / fs::u8path(dir), ec);
        if (ec) st = Status(StatusCode::kInternal, "cannot install the runtime: " + ec.message());
    }
    if (st.ok()) {
        Json settings = emptySettings();
        settings["runtime"] = {
            {"version", options_.package.version},
            {"dir", dir},
            {"installed_by", user},
            {"installed_at",
             formatLocalTime(options_.clock ? options_.clock() : std::chrono::system_clock::now())},
            {"files", std::move(files)}};
        st = save(settings);
    }
    if (!st.ok()) {
        fs::remove_all(unpacked, ec);
        fs::remove_all(root / fs::u8path(dir), ec);
        return st;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        damaged_ = Status::Ok();
    }
    options_.uploads->remove(upload_id);
    configurePlugin();
    // 换下来的。正加载着的删不掉，下次启动时再删。
    const Json& old = before.settings["runtime"];
    bool removed = false;
    if (!old.is_null()) removeNamedDir(root, old["dir"].get<std::string>(), &removed);
    return st;
}

Status Acceleration::remove(std::string* version) {
    version->clear();
    const Snapshot before = snapshot();
    if (before.state == "unavailable" || before.settings["runtime"].is_null()) return Status::Ok();
    const Status st = save(emptySettings());
    if (!st.ok()) return st;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        damaged_ = Status::Ok();
    }
    configurePlugin();
    const Json& runtime = before.settings["runtime"];
    *version = runtime["version"].get<std::string>();
    bool removed = false;
    removeNamedDir(fs::u8path(options_.data_dir) / kRootDir, runtime["dir"].get<std::string>(),
                   &removed);
    std::error_code ec;
    fs::remove_all(fs::u8path(cacheDir()), ec);
    if (ec) logError("[acceleration] cannot delete the compiled models: " + ec.message());
    return st;
}

}  // namespace station
}  // namespace oi
