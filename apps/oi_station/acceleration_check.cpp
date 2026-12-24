// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "acceleration_check.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/utsname.h>
#endif

#include "base64.h"
#include "config_files.h"
#include "file_write.h"
#include "oi/context.h"
#include "oi/inference.h"
#include "oi/select_backend.h"
#include "oi/tensorrt_control.h"
#include "result_compare.h"
#include "station_log.h"
#include "time_text.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr char kResultFile[] = "acceleration_check.json";
constexpr char kGpuBackend[] = "infer.tensorrt";
constexpr const char* kSteps[] = {"gpu", "runtime", "compute", "load", "compare", "speed"};
constexpr std::size_t kDeviceSteps = 3;  // 没选模型时只做前三步
constexpr int kGeneratedImages = 3;
// CPU 上只跑这么多次、这么久，够比个快慢就行。
constexpr int kMaxCpuRuns = 100;
constexpr std::chrono::seconds kMaxCpuTime{60};
// 模型在图上一个目标都没有时，改看分数这么低的，不然什么都没比。
constexpr double kLowThreshold = 0.05;

// 很小的模型，自己写的：x [1,1,8,8] 和 3×3 的核 1~9 卷积，输出 y [1,1,6,6]。
constexpr char kTinyModel[] =
    "CAgSADqHAQoPCgF4CgFrEgF5IgRDb252EgVjaGVjayozCAEIAQgDCAMQASIkAACAPwAAAEAAAEBAAACAQAAAoEAAAMBA"
    "AADgQAAAAEEAABBBQgFrWhsKAXgSFgoUCAESEAoCCAEKAggBCgIICAoCCAhiGwoBeRIWChQIARIQCgIIAQoCCAEKAggG"
    "CgIIBkIECgAQEQ";

double millisecondsSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

Json number(double v) { return std::isfinite(v) ? Json(v) : Json(nullptr); }

Json timingJson(std::vector<double> ms) {
    std::sort(ms.begin(), ms.end());
    double sum = 0;
    for (const double v : ms) sum += v;
    const auto at = [&ms](double p) {
        const double rank = std::ceil(p * static_cast<double>(ms.size())) - 1;
        return ms[static_cast<std::size_t>(std::max(0.0, rank))];
    };
    return {{"mean", sum / static_cast<double>(ms.size())},
            {"p50", at(0.5)},
            {"p95", at(0.95)},
            {"max", ms.back()}};
}

// 三通道的渐变底色加几个方块、斜线和噪声，每张不一样，每次都一样。
Image generatedImage(int index) {
    Image image = Image::allocate(1280, 960, 3, PixelDepth::kU8);
    std::uint32_t random = 2463534242u + static_cast<std::uint32_t>(index);
    for (int y = 0; y < image.height; ++y) {
        std::uint8_t* row = image.data.get() + static_cast<std::size_t>(y) * image.stride;
        for (int x = 0; x < image.width; ++x) {
            random ^= random << 13, random ^= random >> 17, random ^= random << 5;
            const int noise = static_cast<int>(random % 9);
            const bool block = (x / 160 + y / 160 + index) % 5 == 0;
            const bool line = (x + 2 * y + 97 * index) % 311 < 6;
            const int base = line ? 220 : block ? 60 : 110 + x * 60 / image.width;
            for (int c = 0; c < 3; ++c) {
                row[3 * x + c] = static_cast<std::uint8_t>(base + noise + 8 * c);
            }
        }
    }
    return image;
}

const char* operatorFor(const std::string& task) {
    return task == "detect"    ? "detect.rf_detr"
           : task == "segment" ? "segment.rf_detr"
           : task == "anomaly" ? "anomaly.dinomaly"
                               : nullptr;
}

}  // namespace

// 一步没通过。reason 可以为空。
struct AccelerationCheck::Failure {
    Status status;
    std::string reason;
};

namespace {
struct Cancelled {};
}  // namespace

// 只有一个模型节点的流程，两边各一个，和检测时用的是同样的算子。
struct AccelerationCheck::Runner {
    bool anomaly = false;
    double threshold = 0.5;
    std::unique_ptr<Flow> gpu, cpu;
    std::string reference;    // CPU 上的推理后端
    Image first;              // 第一张图，测速度用
    AnomalyResult first_map;  // 它在 CPU 上的结果
    std::vector<Detection> first_targets;

    static Status loadFlow(const Registry& registry, const CheckRequest& request,
                           const std::string& backend, const std::string& device,
                           std::unique_ptr<Flow>* out) {
        Json params = {{"model_path", request.onnx_path}, {"backend", backend}, {"device", device}};
        // 比较时要看得到分数比阈值低一点的目标。
        if (request.task != "anomaly") {
            params["score_threshold"] = kLowThreshold - kMaxScoreDiff;
        }
        const Json flow = {{"format", "openinspect.flow"},
                           {"version", 1},
                           {"name", "check"},
                           {"inputs", Json::array({{{"name", "image"}, {"type", "Image"}}})},
                           {"nodes", Json::array({{{"id", "model"},
                                                   {"op", operatorFor(request.task)},
                                                   {"params", std::move(params)},
                                                   {"inputs", {{"image", "input.image"}}}}})}};
        return Flow::fromJson(flow.dump(), registry, out);
    }

    Status run(Flow& flow, const Image& image, std::vector<Detection>* targets, AnomalyResult* map,
               double* ms) const {
        Context ctx;
        ctx.set("input.image", Value(image));
        FlowRunReport report;
        const Status st = flow.run(ctx, &report);
        if (!st.ok()) return st;
        *ms = report.nodes.at(0).elapsed_ms;
        if (anomaly) {
            const auto* result = ctx.get<AnomalyResult>("model.result");
            if (result == nullptr) return Status(StatusCode::kInternal, "no result");
            *map = *result;
        } else {
            const auto* result = ctx.get<std::vector<Detection>>("model.detections");
            if (result == nullptr) return Status(StatusCode::kInternal, "no result");
            *targets = *result;
        }
        return st;
    }
};

AccelerationCheck::AccelerationCheck(AccelerationCheckOptions options)
    : options_(std::move(options)) {}

AccelerationCheck::~AccelerationCheck() { cancel(); }

std::chrono::system_clock::time_point AccelerationCheck::now() const {
    return options_.clock ? options_.clock() : std::chrono::system_clock::now();
}

std::string AccelerationCheck::workDir() const {
    return (fs::u8path(options_.data_dir) / "cache" / "tensorrt-check").u8string();
}

void AccelerationCheck::open() {
    if (options_.data_dir.empty()) return;
    std::error_code ec;
    fs::remove_all(fs::u8path(workDir()), ec);
    ConfigText text;
    if (!readConfigText((fs::u8path(options_.data_dir) / kResultFile).u8string(), &text).ok()) {
        return;
    }
    Json check = Json::parse(text.bytes, nullptr, false);
    bool valid = check.is_object() && check.contains("id") && check["id"].is_number_integer() &&
                 check.contains("state") && check.contains("steps") && check["steps"].is_array();
    for (std::size_t i = 0; valid && i < check["steps"].size(); ++i) {
        valid = check["steps"][i].is_object() && check["steps"][i].contains("state");
    }
    if (!valid) {
        logError("[acceleration] " + text.path + " is damaged");
        return;
    }
    if (check["state"] == "running") {
        // 显卡驱动出错可能把整个服务带崩，要让人看得到停在哪一步。
        check["state"] = "failed";
        check["finished_at"] = formatLocalTime(now());
        for (auto& s : check["steps"]) {
            if (s["state"] == "running") {
                s["state"] = "failed";
                s["error"] = {{"code", "Internal"},
                              {"reason", "gpu_failed"},
                              {"message", "the service stopped during this step"}};
            } else if (s["state"] == "pending") {
                s["state"] = "skipped";
            }
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    check_ = std::move(check);
}

Json AccelerationCheck::latest() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return check_;
}

Json AccelerationCheck::start(CheckRequest request) {
    std::lock_guard<std::mutex> threads(thread_mutex_);
    if (thread_.joinable()) thread_.join();  // 上一次的已经做完
    Json check;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::int64_t last = check_.is_null() ? 0 : check_["id"].get<std::int64_t>();
        check["id"] = last + 1;
        check["state"] = "running";
        check["request"] = request.request;
        check["started_by"] = request.user;
        check["started_at"] = formatLocalTime(now());
        check["finished_at"] = nullptr;
        check["progress"] = {{"fraction", 0.0}, {"remaining_sec", nullptr}};
        check["steps"] = Json::array();
        for (std::size_t i = 0; i < std::size(kSteps); ++i) {
            const bool skip = request.onnx_path.empty() && i >= kDeviceSteps;
            check["steps"].push_back(
                {{"id", kSteps[i]}, {"state", skip ? "skipped" : "pending"}, {"error", nullptr}});
        }
        for (const char* key : {"environment", "load", "compare", "speed"}) check[key] = nullptr;
        check_ = check;
        last_change_ = {};
    }
    cancel_ = false;
    running_ = true;
    thread_ = std::thread([this, r = std::move(request)]() mutable { run(std::move(r)); });
    return check;
}

void AccelerationCheck::cancel() {
    std::lock_guard<std::mutex> threads(thread_mutex_);
    cancel_ = true;
    if (thread_.joinable()) thread_.join();
}

void AccelerationCheck::throwIfCancelled() const {
    if (cancel_) throw Cancelled{};
}

// 改检查对象。换步骤（force）时存盘、马上推，别的时候最多每秒推一次。
void AccelerationCheck::update(const std::function<void(Json&)>& change, bool force) {
    Json copy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        change(check_);
        const auto t = Clock::now();
        if (!force && t - last_change_ < std::chrono::seconds(1)) return;
        last_change_ = t;
        copy = check_;
    }
    if (force) {
        const Status st = replaceFileDurably(
            (fs::u8path(options_.data_dir) / kResultFile).u8string(), configFileText(copy));
        if (!st.ok()) logError("[acceleration] " + st.message());
    }
    if (options_.on_change) options_.on_change(copy);
}

void AccelerationCheck::progress(double fraction, const Json& remaining_sec) {
    update(
        [&](Json& check) {
            check["progress"] = {{"fraction", fraction}, {"remaining_sec", remaining_sec}};
        },
        false);
}

void AccelerationCheck::run(CheckRequest request) {
    std::string state = "passed";
    std::optional<Failure> failure;
    try {
        runSteps(request);
    } catch (const Cancelled&) {
        state = "cancelled";
    } catch (const Failure& f) {
        failure = f;
    } catch (const std::exception& e) {
        failure = Failure{Status(StatusCode::kInternal, e.what()), ""};
    }
    if (failure) state = "failed";
    runner_.reset();  // 放掉显存
    options_.acceleration->endCheck(state == "passed" && !request.onnx_path.empty(), workDir());
    update(
        [&](Json& check) {
            // 和结果一起变：看到做完的人马上就能打开、开始运行。
            running_ = false;
            check["state"] = state;
            check["finished_at"] = formatLocalTime(now());
            check["progress"]["remaining_sec"] = 0;
            if (state == "passed") check["progress"]["fraction"] = 1.0;
            for (auto& s : check["steps"]) {
                if (failure && s["state"] == "running") {
                    s["state"] = "failed";
                    s["error"] = {{"code", statusCodeName(failure->status.code())}};
                    if (!failure->reason.empty()) s["error"]["reason"] = failure->reason;
                    s["error"]["message"] = failure->status.message();
                } else if (s["state"] == "pending" || s["state"] == "running") {
                    s["state"] = "skipped";
                }
            }
        },
        true);
    if (request.on_finish) request.on_finish(latest());
}

void AccelerationCheck::step(const char* id, const std::function<void()>& work) {
    throwIfCancelled();
    const auto setState = [this, id](const char* state) {
        update(
            [&](Json& check) {
                for (auto& s : check["steps"]) {
                    if (s["id"] == id) s["state"] = state;
                }
            },
            true);
    };
    setState("running");
    work();
    setState("ok");
}

void AccelerationCheck::runSteps(const CheckRequest& request) {
    Acceleration& acceleration = *options_.acceleration;
    step("gpu", [&] {
        GpuInfo gpu;
        const std::string reason = acceleration.checkGpu(&gpu);
        update(
            [&](Json& check) {
                check["environment"] = {
                    {"service_version", options_.service_version},
                    {"os", systemName()},
                    {"gpu", gpu.name.empty() ? Json(nullptr) : Json(gpu.name)},
                    {"driver", gpu.name.empty() ? Json(nullptr) : Json(gpu.driver)},
                    {"runtime", nullptr}};
            },
            false);
        if (reason.empty()) return;
        throw Failure{
            Status(StatusCode::kUnavailable, reason == "no_gpu" ? "no NVIDIA GPU or driver found"
                                             : reason == "driver_too_old"
                                                 ? "the driver " + gpu.driver + " is too old"
                                                 : gpu.name + " is older than the RTX 30 series"),
            reason};
    });
    step("runtime", [&] {
        std::string reason, version;
        const Status st = acceleration.checkRuntime(workDir(), &version, &reason);
        if (!st.ok()) throw Failure{st, reason};
        update([&](Json& check) { check["environment"]["runtime"] = version; }, false);
    });
    step("compute", [&] { computeStep(); });
    if (request.onnx_path.empty()) return;
    runner_ = std::make_unique<Runner>();
    step("load", [&] { load(request); });
    step("compare", [&] { compare(request); });
    step("speed", [&] { speed(request); });
}

namespace {

std::string failureReason(const Status& st, const char* otherwise) {
    return st.message().find(tensorrt::kOutOfMemoryPrefix) != std::string::npos ? "out_of_memory"
                                                                                : otherwise;
}

}  // namespace

void AccelerationCheck::computeStep() {
    const auto fail = [](const Status& st) { throw Failure{st, failureReason(st, "gpu_failed")}; };
    std::vector<std::uint8_t> onnx;
    decodeBase64(kTinyModel, Base64Alphabet::kStandard, &onnx);
    const fs::path path = fs::u8path(workDir()) / "tiny.onnx";
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    Status st = writeFileDurably(path.u8string(), std::string(onnx.begin(), onnx.end()));
    if (!st.ok()) throw Failure{st, ""};
    std::unique_ptr<IInferenceBackend> backend;
    st = options_.registry->createBackend(kGpuBackend, &backend);
    if (!st.ok()) fail(st);
    ModelSpec spec;
    spec.onnx_path = path.u8string();
    st = backend->load(spec);
    if (!st.ok()) fail(st);
    std::vector<Tensor> inputs(1), outputs;
    inputs[0].shape = {1, 1, 8, 8};
    for (int i = 0; i < 64; ++i) inputs[0].data.push_back(static_cast<float>(i % 13) - 5.0f);
    st = backend->infer(inputs, &outputs);
    if (!st.ok()) fail(st);
    bool right = outputs.size() == 1 && outputs[0].data.size() == 36;
    for (int y = 0; right && y < 6; ++y) {
        for (int x = 0; x < 6; ++x) {
            float sum = 0;
            for (int k = 0; k < 9; ++k) {
                sum += static_cast<float>(k + 1) *
                       inputs[0].data[static_cast<std::size_t>((y + k / 3) * 8 + x + k % 3)];
            }
            const float got = outputs[0].data[static_cast<std::size_t>(y * 6 + x)];
            right = right && std::abs(got - sum) < 0.01f;
        }
    }
    backend.reset();
    fs::remove(path, ec);
    if (!right) {
        fail(Status(StatusCode::kInternal, "the GPU computed a wrong result for a small model"));
    }
    progress(0.05, nullptr);
}

void AccelerationCheck::load(const CheckRequest& request) {
    if (operatorFor(request.task) == nullptr) {
        throw Failure{Status(StatusCode::kInvalidArgument,
                             "models for " + request.task + " cannot be checked"),
                      "model_not_supported"};
    }
    Runner& r = *runner_;
    r.anomaly = request.task == "anomaly";
    double ms[2] = {0, 0};
    // 第一次编译，存进这次检查自己的目录；第二次从存下的加载。
    for (double& elapsed : ms) {
        throwIfCancelled();
        r.gpu.reset();
        const auto begin = Clock::now();
        const Status st =
            Runner::loadFlow(*options_.registry, request, kGpuBackend, "auto", &r.gpu);
        if (!st.ok()) throw Failure{st, failureReason(st, "model_not_supported")};
        elapsed = millisecondsSince(begin);
    }
    update([&](Json& check) { check["load"] = {{"compile_ms", ms[0]}, {"cached_ms", ms[1]}}; },
           false);
    progress(0.3, nullptr);
}

void AccelerationCheck::compare(const CheckRequest& request) {
    Runner& r = *runner_;
    std::unique_ptr<IInferenceBackend> reference;
    Status st = selectBackend(*options_.registry, "auto", "cpu", &reference);
    if (st.ok()) {
        r.reference = reference->info().name;
        reference.reset();
        st = Runner::loadFlow(*options_.registry, request, r.reference, "cpu", &r.cpu);
    }
    if (!st.ok()) {
        throw Failure{Status(st.code(), "cannot run the model on the CPU: " + st.message()), ""};
    }

    const bool generated = request.images.empty();
    const std::size_t count = generated ? kGeneratedImages : request.images.size();
    struct Pair {
        std::vector<Detection> gpu, cpu;
    };
    std::vector<Pair> pairs(count);
    ResultDiff diff;
    for (std::size_t i = 0; i < count; ++i) {
        throwIfCancelled();
        Image image;
        if (generated) {
            image = generatedImage(static_cast<int>(i));
        } else {
            st = request.images[i](&image);
            if (!st.ok()) throw Failure{st, ""};
        }
        AnomalyResult gpu_map, cpu_map;
        double ms = 0;
        st = r.run(*r.gpu, image, &pairs[i].gpu, &gpu_map, &ms);
        if (!st.ok()) throw Failure{st, failureReason(st, "gpu_failed")};
        st = r.run(*r.cpu, image, &pairs[i].cpu, &cpu_map, &ms);
        if (!st.ok()) {
            throw Failure{Status(st.code(), "cannot run the model on the CPU: " + st.message()),
                          ""};
        }
        if (r.anomaly) diff.add(compareAnomaly(gpu_map, cpu_map));
        if (i == 0) {
            r.first = image;
            r.first_map = cpu_map;
            r.first_targets = pairs[i].cpu;
        }
        progress(0.3 + 0.2 * static_cast<double>(i + 1) / static_cast<double>(count), nullptr);
    }
    if (!r.anomaly) {
        // 按模型自己的阈值一个目标都没有时，降低阈值再比。
        for (const double threshold : {request.threshold, kLowThreshold}) {
            r.threshold = std::max(threshold, kLowThreshold);
            diff = {};
            for (const Pair& p : pairs) {
                diff.add(compareDetections(p.gpu, p.cpu, r.threshold));
            }
            if (diff.targets > 0) break;
        }
    }
    update(
        [&](Json& check) {
            const auto detections = [&r](const Json& v) { return r.anomaly ? Json(nullptr) : v; };
            check["compare"] = {
                {"reference", r.reference},
                {"images", count},
                {"generated", generated},
                {"targets", detections(diff.targets)},
                {"unmatched", detections(diff.unmatched)},
                {"max_box_diff_px", detections(number(diff.max_box_diff_px))},
                {"max_score_diff", number(diff.max_score_diff)},
                {"max_map_diff", r.anomaly ? number(diff.max_map_diff) : Json(nullptr)}};
        },
        false);
    if (!diff.withinTolerance(r.anomaly)) {
        throw Failure{Status(StatusCode::kInternal,
                             "the results on the GPU differ too much from " + r.reference),
                      "mismatch"};
    }
}

void AccelerationCheck::speed(const CheckRequest& request) {
    Runner& r = *runner_;
    const auto begin = Clock::now();
    const std::chrono::minutes duration(request.minutes);
    std::vector<double> gpu_ms, cpu_ms;
    for (int i = 0;; ++i) {
        throwIfCancelled();
        const double elapsed = millisecondsSince(begin) / 1000;
        const double total = request.minutes > 0 ? 60.0 * request.minutes
                             : i == 0            ? 0
                                                 : elapsed / i * request.runs;
        const double done = request.minutes > 0
                                ? std::min(1.0, elapsed / total)
                                : static_cast<double>(i) / static_cast<double>(request.runs);
        progress(0.5 + 0.4 * done,
                 total > 0 ? Json(static_cast<int>(std::ceil(std::max(0.0, total - elapsed))))
                           : Json(nullptr));
        // 至少跑一次。
        if (i > 0 && (request.minutes > 0 ? Clock::now() - begin >= duration : i >= request.runs)) {
            break;
        }
        std::vector<Detection> targets;
        AnomalyResult map;
        double ms = 0;
        const Status st = r.run(*r.gpu, r.first, &targets, &map, &ms);
        if (!st.ok()) throw Failure{st, failureReason(st, "gpu_failed")};
        gpu_ms.push_back(ms);
        // 跑久了结果也不能变。
        const ResultDiff diff = r.anomaly
                                    ? compareAnomaly(map, r.first_map)
                                    : compareDetections(targets, r.first_targets, r.threshold);
        if (!diff.withinTolerance(r.anomaly)) {
            throw Failure{Status(StatusCode::kInternal,
                                 "the result on the GPU changed in run " + std::to_string(i + 1)),
                          "mismatch"};
        }
    }
    const int cpu_runs = request.minutes > 0 ? kMaxCpuRuns : std::min(request.runs, kMaxCpuRuns);
    const auto cpu_begin = Clock::now();
    for (int i = 0; i < cpu_runs && (i == 0 || Clock::now() - cpu_begin < kMaxCpuTime); ++i) {
        throwIfCancelled();
        std::vector<Detection> targets;
        AnomalyResult map;
        double ms = 0;
        const Status st = r.run(*r.cpu, r.first, &targets, &map, &ms);
        if (!st.ok()) throw Failure{st, ""};
        cpu_ms.push_back(ms);
        progress(0.9 + 0.1 * (i + 1) / cpu_runs, nullptr);
    }
    const std::size_t runs = gpu_ms.size();
    update(
        [&](Json& check) {
            check["speed"] = {{"runs", runs},
                              {"gpu_ms", timingJson(std::move(gpu_ms))},
                              {"cpu_ms", timingJson(std::move(cpu_ms))}};
        },
        false);
}

std::string systemName() {
#if defined(_WIN32)
    // GetVersionEx 对没有声明支持的程序说谎，ntdll 的这个函数不会。
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW info = {};
    info.dwOSVersionInfoSize = sizeof(info);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto get_version =
        ntdll == nullptr ? nullptr
                         : reinterpret_cast<RtlGetVersionFn>(
                               reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion")));
    if (get_version == nullptr || get_version(&info) != 0) return "Windows";
    const std::string name = info.dwMajorVersion != 10     ? std::to_string(info.dwMajorVersion)
                             : info.dwBuildNumber >= 22000 ? "11"
                                                           : "10";
    return "Windows " + name + " (" + std::to_string(info.dwBuildNumber) + ")";
#else
    utsname info = {};
    if (uname(&info) != 0) return "unknown";
    return std::string(info.sysname) + " " + info.release;
#endif
}

}  // namespace station
}  // namespace oi
