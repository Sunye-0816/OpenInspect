// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// infer.tensorrt
// 里不碰显卡的部分：开关、选显卡、参数检查、编译结果的存放和失效、出错重试、数据转换。
// 用假的显卡接口，不需要 NVIDIA 显卡和运行库。退出码 = 失败的检查数。
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "../common/onnx_test_models.h"
#include "engine_cache.h"
#include "oi/license_policy.h"
#include "oi/registry.h"
#include "oi/select_backend.h"
#include "tensorrt_backend.h"

namespace fs = std::filesystem;
namespace trt = oi::tensorrt;
using namespace oi::infer_tensorrt;
using oi::Status;
using oi::StatusCode;

namespace {

int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

// ---------- 假的显卡 ----------

struct Fake {
    Status open_status;
    std::string open_reason;
    std::string version = "1.8.2.18", driver = "12.9";
    std::vector<trt::Device> devices = {{0, "NVIDIA GeForce RTX 4060", 89, true}};
    Status compile_status, run_status;
    std::vector<Status> load_statuses;  // 依次用掉，用完了都成功
    std::string kernels;                // 跑过一次以后能存下来的
    // 记下插件怎么调的
    int opens = 0, compiles = 0, loads = 0, runs = 0, last_device = -1;
    std::string opened_dir, last_engine, last_kernels;
    std::vector<std::vector<std::int64_t>> last_shapes;
    bool warm_up_was_zero = true;
} g_fake;

// 输入 x float[1,3]、id int64[2]、flag bool[2]、small int8[2]；输出是 2x 和其余原样。
class FakeModel : public IGpuModel {
public:
    FakeModel() {
        infos_ = {{"x", {1, 3}, ElementType::kFloat32},
                  {"id", {2}, ElementType::kInt64},
                  {"flag", {2}, ElementType::kBool},
                  {"small", {2}, ElementType::kInt8}};
        buffers_ = {std::vector<char>(12), std::vector<char>(16), std::vector<char>(2),
                    std::vector<char>(2)};
        for (auto& buffer : buffers_) std::memset(buffer.data(), 0x7f, buffer.size());
        results_ = buffers_;
    }
    const std::vector<TensorInfo>& inputs() const override { return infos_; }
    const std::vector<TensorInfo>& outputs() const override { return infos_; }
    void* inputBuffer(std::size_t index) override { return buffers_[index].data(); }
    const void* outputBuffer(std::size_t index) const override { return results_[index].data(); }
    Status run() override {
        if (++g_fake.runs == 1) {
            for (const auto& buffer : buffers_) {
                for (const char c : buffer) g_fake.warm_up_was_zero &= c == 0;
            }
        }
        if (!g_fake.run_status.ok()) return g_fake.run_status;
        results_ = buffers_;
        float x[3];
        std::memcpy(x, buffers_[0].data(), sizeof(x));
        for (float& v : x) v *= 2.0f;
        std::memcpy(results_[0].data(), x, sizeof(x));
        return Status::Ok();
    }
    Status takeKernels(std::string* kernels) override {
        *kernels = g_fake.kernels;
        return Status::Ok();
    }

private:
    std::vector<TensorInfo> infos_;
    std::vector<std::vector<char>> buffers_, results_;
};

class FakeRuntime : public IGpuRuntime {
public:
    std::string version() const override { return g_fake.version; }
    std::string driverVersion() const override { return g_fake.driver; }
    const std::vector<trt::Device>& devices() const override { return g_fake.devices; }
    Status compile(const std::string& onnx, const std::vector<std::vector<std::int64_t>>& shapes,
                   bool turing, std::string* engine) override {
        ++g_fake.compiles;
        g_fake.last_shapes = shapes;
        if (!g_fake.compile_status.ok()) return g_fake.compile_status;
        *engine = "engine of " + onnx + (turing ? " (turing)" : "");
        return Status::Ok();
    }
    Status load(const std::string& engine, const std::string& kernels, int device,
                std::unique_ptr<IGpuModel>* model) override {
        ++g_fake.loads;
        CHECK(engine.rfind("engine of ", 0) == 0);
        g_fake.last_engine = engine;
        g_fake.last_kernels = kernels;
        g_fake.last_device = device;
        if (!g_fake.load_statuses.empty()) {
            const Status st = g_fake.load_statuses.front();
            g_fake.load_statuses.erase(g_fake.load_statuses.begin());
            if (!st.ok()) return st;
        }
        *model = std::make_unique<FakeModel>();
        return Status::Ok();
    }
};

Status openFake(const std::string& dir, std::shared_ptr<IGpuRuntime>* runtime,
                std::string* reason) {
    ++g_fake.opens;
    g_fake.opened_dir = dir;
    if (!g_fake.open_status.ok()) {
        *reason = g_fake.open_reason;
        return g_fake.open_status;
    }
    *runtime = std::make_shared<FakeRuntime>();
    return Status::Ok();
}

struct Setup {
    Setup() : dir(oi::test_onnx::makeUniqueTempDir("oi_显卡加速")) {
        g_fake = {};
        settings.enabled = true;
        settings.runtime_dir = (dir / "runtime").u8string();
        settings.cache_dir = (dir / fs::u8path("缓存")).u8string();
        spec.onnx_path = writeModel("model.onnx", "weights 1");
    }
    ~Setup() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    std::string writeModel(const std::string& name, const std::string& content) const {
        const fs::path path = dir / fs::u8path(name);
        std::ofstream(path, std::ios::binary) << content;
        return path.u8string();
    }
    Status load(const oi::ModelSpec& s) {
        TensorRtBackend backend(host());
        return backend.load(s);
    }
    RuntimeHost& host() {
        if (!host_) host_ = std::make_unique<RuntimeHost>(&openFake, settings);
        return *host_;
    }
    // 像重新启动了服务一样：缓存还在，运行库要重新加载。
    void restart() { host_.reset(); }

    fs::path dir;
    trt::Settings settings;
    oi::ModelSpec spec;

private:
    std::unique_ptr<RuntimeHost> host_;
};

// ---------- 能不能用 ----------

void testInfo() {
    Setup s;
    const oi::BackendInfo info = TensorRtBackend(s.host()).info();
    CHECK(info.name == "infer.tensorrt");
    CHECK(info.priority == 300);
    CHECK(oi::evaluateLicense(info.license) == oi::LicenseDecision::kAllowed);
    CHECK(g_fake.opens == 0);  // 只问信息不加载运行库
}

void testAvailable() {
    Setup s;
    const TensorRtBackend backend(s.host());
    CHECK(backend.available());
    CHECK(backend.available());
    CHECK(g_fake.opens == 1);  // 加载成功以后不再加载
    CHECK(g_fake.opened_dir == s.settings.runtime_dir);

    // 关掉马上起作用，正在用的模型不受影响
    TensorRtBackend loaded(s.host());
    CHECK(loaded.load(s.spec).ok());
    s.settings.enabled = false;
    s.host().configure(s.settings);
    CHECK(!backend.available());
    CHECK(contains(s.load(s.spec).message(), "turned off"));
    std::vector<oi::Tensor> outputs;
    CHECK(
        loaded
            .infer(
                {{"", {1, 3}, {1, 2, 3}}, {"", {2}, {0, 0}}, {"", {2}, {0, 0}}, {"", {2}, {0, 0}}},
                &outputs)
            .ok());
    s.settings.enabled = true;
    s.host().configure(s.settings);
    CHECK(backend.available());
}

void testDisabledDoesNotLoadRuntime() {
    Setup s;
    s.settings.enabled = false;
    CHECK(!TensorRtBackend(s.host()).available());
    CHECK(g_fake.opens == 0);
}

void testRuntimeInstalledLater() {
    Setup s;
    g_fake.open_status = {StatusCode::kNotFound, "no runtime in this folder"};
    g_fake.open_reason = trt::kRuntimeMissing;
    const TensorRtBackend backend(s.host());
    CHECK(!backend.available());
    trt::Probe probe;
    s.host().probe(&probe);
    CHECK(probe.reason == trt::kRuntimeMissing);
    CHECK(probe.message == "no runtime in this folder");
    const Status st = s.load(s.spec);
    CHECK(st.code() == StatusCode::kUnavailable);
    CHECK(contains(st.message(), "no runtime in this folder"));

    g_fake.open_status = Status::Ok();  // 装好了，不用重启
    CHECK(backend.available());
    s.host().probe(&probe);
    CHECK(probe.reason.empty() && probe.message.empty());
    CHECK(probe.runtime_version == "1.8.2.18" && probe.driver_version == "12.9");
    CHECK(probe.devices.size() == 1);
}

void testDevices() {
    Setup s;
    const trt::Device old_gpu{0, "NVIDIA GeForce GTX 1080", 61, false};
    const trt::Device new_gpu{1, "NVIDIA GeForce RTX 5070", 120, true};
    trt::Probe probe;

    g_fake.devices = {old_gpu};
    CHECK(!TensorRtBackend(s.host()).available());
    s.host().probe(&probe);
    CHECK(probe.reason == trt::kNotSupported);
    CHECK(s.load(s.spec).code() == StatusCode::kUnavailable);

    g_fake.devices = {};
    CHECK(!TensorRtBackend(s.host()).available());
    s.host().probe(&probe);
    CHECK(probe.reason == trt::kGpuNotAccessible);

    g_fake.devices = {old_gpu, new_gpu};
    CHECK(TensorRtBackend(s.host()).available());
    for (const char* device : {"auto", "gpu", "cuda", "gpu:1", "cuda:1"}) {
        g_fake.last_device = -1;
        s.spec.device = device;
        CHECK(s.load(s.spec).ok());
        CHECK(g_fake.last_device == 1);
    }
    s.spec.device = "gpu:0";
    CHECK(contains(s.load(s.spec).message(), "GTX 1080"));
    s.spec.device = "gpu:7";
    CHECK(s.load(s.spec).code() == StatusCode::kUnavailable);
    for (const char* device : {"cpu", "gpu:", "gpu:x", "gpu:-1", "gpu:1234", "GPU", ""}) {
        s.spec.device = device;
        CHECK(s.load(s.spec).code() == StatusCode::kInvalidArgument);
    }
}

// 流程指定了在 CPU 上跑的，打开显卡加速以后照旧在 CPU 上跑。
class CpuBackend : public oi::IInferenceBackend {
public:
    oi::BackendInfo info() const override {
        return {"infer.cpu", "1.0.0", "Apache-2.0", "for tests", 100};
    }
    bool available() const override { return true; }
    Status load(const oi::ModelSpec&) override { return Status::Ok(); }
    std::vector<oi::TensorDesc> inputs() const override { return {}; }
    std::vector<oi::TensorDesc> outputs() const override { return {}; }
    Status infer(const std::vector<oi::Tensor>&, std::vector<oi::Tensor>*) override {
        return Status::Ok();
    }
};

RuntimeHost* g_host = nullptr;

void testSelectBackend() {
    Setup s;
    g_host = &s.host();
    oi::Registry registry;
    CHECK(registry
              .addBackend([]() -> std::unique_ptr<oi::IInferenceBackend> {
                  return std::make_unique<CpuBackend>();
              })
              .ok());
    CHECK(registry
              .addBackend([]() -> std::unique_ptr<oi::IInferenceBackend> {
                  return std::make_unique<TensorRtBackend>(*g_host);
              })
              .ok());
    const auto selected = [&](const char* backend, const char* device) -> std::string {
        std::unique_ptr<oi::IInferenceBackend> out;
        const Status st = oi::selectBackend(registry, backend, device, &out);
        return st.ok() ? out->info().name : st.message();
    };
    CHECK(selected("auto", "auto") == "infer.tensorrt");
    CHECK(selected("auto", "gpu") == "infer.tensorrt");
    CHECK(selected("auto", "cpu") == "infer.cpu");
    CHECK(selected("infer.tensorrt", "cpu") == "infer.tensorrt");  // 指定了后端就听流程的
    CHECK(selected("infer.cpu", "auto") == "infer.cpu");
    s.settings.enabled = false;
    s.host().configure(s.settings);
    CHECK(selected("auto", "auto") == "infer.cpu");
    CHECK(contains(selected("infer.tensorrt", "auto"), "not available"));
}

// ---------- 加载 ----------

void testArguments() {
    Setup s;
    oi::ModelSpec spec = s.spec;
    spec.precision = "fp16";
    CHECK(s.load(spec).code() == StatusCode::kInvalidArgument);
    spec = s.spec;
    spec.options["openvino.num_threads"] = "2";  // 别的后端的选项不管
    CHECK(s.load(spec).ok());
    spec.options["tensorrt.threads"] = "2";
    CHECK(contains(s.load(spec).message(), "tensorrt.threads"));
    spec = s.spec;
    spec.onnx_path = "";
    CHECK(s.load(spec).code() == StatusCode::kInvalidArgument);
    spec.onnx_path = (s.dir / "missing.onnx").u8string();
    CHECK(s.load(spec).code() == StatusCode::kNotFound);
    spec.onnx_path = s.dir.u8string();
    CHECK(s.load(spec).code() == StatusCode::kInvalidArgument);

    TensorRtBackend backend(s.host());
    CHECK(backend.infer({}, nullptr).code() == StatusCode::kFailedPrecondition);
    CHECK(backend.load(s.spec).ok());
    CHECK(backend.load(s.spec).code() == StatusCode::kFailedPrecondition);
    CHECK(backend.inputs().size() == 4 && backend.outputs().size() == 4);
    CHECK((backend.inputs()[0].shape == std::vector<std::int64_t>{1, 3}));
}

void testEngineIsCached() {
    Setup s;
    g_fake.kernels = "kernels 1";
    CHECK(s.load(s.spec).ok());
    CHECK(g_fake.compiles == 1 && g_fake.last_kernels.empty());
    CHECK(g_fake.runs == 1 && g_fake.warm_up_was_zero);  // 先空跑一次
    CHECK(s.load(s.spec).ok());
    CHECK(g_fake.compiles == 1 && g_fake.last_kernels == "kernels 1");
    s.restart();
    CHECK(s.load(s.spec).ok());
    CHECK(g_fake.compiles == 1);

    // 同样内容换个名字照样能用；内容变了、运行库换了版本要重新编译
    oi::ModelSpec copy = s.spec;
    copy.onnx_path = s.writeModel("零件B.onnx", "weights 1");
    CHECK(s.load(copy).ok());
    CHECK(g_fake.compiles == 1);
    s.writeModel("model.onnx", "weights 2");
    CHECK(s.load(s.spec).ok());
    CHECK(g_fake.compiles == 2 && g_fake.last_kernels.empty());
    g_fake.version = "1.9.0.1";
    CHECK(s.load(s.spec).ok());
    CHECK(g_fake.compiles == 3 && g_fake.last_kernels.empty());

    // 换了显卡或驱动：引擎照用，只重新编译显卡程序
    CHECK(s.load(s.spec).ok());
    CHECK(g_fake.last_kernels == "kernels 1");
    g_fake.driver = "13.0";
    CHECK(s.load(s.spec).ok());
    CHECK(g_fake.compiles == 3 && g_fake.last_kernels.empty());
    g_fake.devices[0].name = "NVIDIA GeForce RTX 4070";
    CHECK(s.load(s.spec).ok());
    CHECK(g_fake.compiles == 3 && g_fake.last_kernels.empty());

    // GTX 16、RTX 20 系列另编一份，两份都存着
    const trt::Device newer = g_fake.devices[0];
    g_fake.devices[0] = {0, "NVIDIA GeForce RTX 2060", 75, true};
    CHECK(s.load(s.spec).ok() && s.load(s.spec).ok());
    CHECK(g_fake.compiles == 4 && g_fake.last_engine == "engine of weights 2 (turing)");
    g_fake.devices[0] = newer;
    CHECK(s.load(s.spec).ok());
    CHECK(g_fake.compiles == 4 && g_fake.last_engine == "engine of weights 2");

    // 选项里可以另外指定目录；不给目录就不存
    oi::ModelSpec elsewhere = s.spec;
    elsewhere.options["tensorrt.cache_dir"] = (s.dir / "other").u8string();
    CHECK(s.load(elsewhere).ok() && s.load(elsewhere).ok());
    CHECK(g_fake.compiles == 5);
    CHECK(!fs::is_empty(s.dir / "other"));
    elsewhere.options["tensorrt.cache_dir"] = "";
    CHECK(s.load(elsewhere).ok() && s.load(elsewhere).ok());
    CHECK(g_fake.compiles == 7);
}

// 输入尺寸不固定的模型（文字识别）：照给的尺寸编译，每种尺寸各存一份。
void testStaticShapes() {
    Setup s;
    CHECK(s.load(s.spec).ok());
    CHECK(g_fake.compiles == 1 && g_fake.last_shapes.empty());
    const std::vector<std::vector<std::int64_t>> narrow = {{1, 3, 48, 320}};
    const std::vector<std::vector<std::int64_t>> wide = {{1, 3, 48, 640}};
    s.spec.static_shapes = narrow;
    CHECK(s.load(s.spec).ok());
    CHECK(g_fake.compiles == 2 && g_fake.last_shapes == narrow);
    s.spec.static_shapes = wide;
    CHECK(s.load(s.spec).ok());
    CHECK(g_fake.compiles == 3 && g_fake.last_shapes == wide);
    for (const auto& shapes : {narrow, wide, std::vector<std::vector<std::int64_t>>{}}) {
        s.spec.static_shapes = shapes;
        CHECK(s.load(s.spec).ok());
    }
    CHECK(g_fake.compiles == 3);
    // 13、4 和 1、34 不能当成一样的。
    s.spec.static_shapes = {{13, 4}};
    CHECK(s.load(s.spec).ok());
    s.spec.static_shapes = {{1, 34}};
    CHECK(s.load(s.spec).ok());
    s.spec.static_shapes = {{1}, {34}};
    CHECK(s.load(s.spec).ok());
    CHECK(g_fake.compiles == 6);
}

void testUnusableCacheIsRebuilt() {
    Setup s;
    g_fake.kernels = "kernels 1";
    CHECK(s.load(s.spec).ok());
    // 存着的引擎 TensorRT 不认：扔掉，重新编译一次
    g_fake.load_statuses = {{StatusCode::kInternal, "engine was built by another version"}};
    CHECK(s.load(s.spec).ok());
    CHECK(g_fake.compiles == 2 && g_fake.last_kernels.empty());
    // 刚编译的也加载不了，就不再试
    g_fake.load_statuses = {{StatusCode::kInternal, "bad"}, {StatusCode::kInternal, "still bad"}};
    const int loads = g_fake.loads;
    Status st = s.load(s.spec);
    CHECK(!st.ok() && contains(st.message(), "still bad"));
    CHECK(g_fake.loads == loads + 2);
    // 显存不够和存着的文件无关，不要扔
    CHECK(s.load(s.spec).ok());
    const int compiles = g_fake.compiles;
    g_fake.load_statuses = {
        {StatusCode::kUnavailable, std::string(trt::kOutOfMemoryPrefix) + " (needs 900 MB)"}};
    st = s.load(s.spec);
    CHECK(st.message().rfind(trt::kOutOfMemoryPrefix, 0) == 0);
    CHECK(s.load(s.spec).ok());
    CHECK(g_fake.compiles == compiles);

    // 磁盘上的文件坏了一个字节：同没有一样
    for (const auto& entry : fs::directory_iterator(fs::u8path(s.settings.cache_dir))) {
        std::fstream file(entry.path(), std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(-1, std::ios::end);
        file.put('!');
    }
    CHECK(s.load(s.spec).ok());
    CHECK(g_fake.compiles == compiles + 1 && g_fake.last_kernels.empty());
}

void testErrors() {
    Setup s;
    g_fake.compile_status = {StatusCode::kInvalidArgument, "unsupported operator Foo"};
    Status st = s.load(s.spec);
    CHECK(st.code() == StatusCode::kInvalidArgument);
    CHECK(contains(st.message(), "Foo") && contains(st.message(), "model.onnx"));
    g_fake.compile_status = Status::Ok();

    // 空跑时就出错：加载失败，之后还能再试
    TensorRtBackend backend(s.host());
    g_fake.run_status = {StatusCode::kInternal, "GPU has fallen off the bus"};
    CHECK(contains(backend.load(s.spec).message(), "fallen off"));
    CHECK(backend.inputs().empty());
    g_fake.run_status = Status::Ok();
    CHECK(backend.load(s.spec).ok());

    // 缓存目录建不出来不影响使用
    s.settings.cache_dir = s.writeModel("a file", "") + "/cache";
    s.host().configure(s.settings);
    CHECK(s.load(s.spec).ok());
}

// ---------- 推理 ----------

void testInfer() {
    Setup s;
    TensorRtBackend backend(s.host());
    CHECK(backend.load(s.spec).ok());
    const float big = 1e30f;
    const std::vector<oi::Tensor> inputs = {{"x", {1, 3}, {1.0f, -2.5f, 0.0f}},
                                            {"", {2}, {2.6f, big}},
                                            {"flag", {2}, {0.5f, 0.0f}},
                                            {"small", {2}, {200.0f, -3.4f}}};
    std::vector<oi::Tensor> outputs;
    CHECK(backend.infer(inputs, &outputs).ok());
    CHECK(outputs.size() == 4);
    CHECK(outputs[0].name == "x" && (outputs[0].shape == std::vector<std::int64_t>{1, 3}));
    CHECK((outputs[0].data == std::vector<float>{2.0f, -5.0f, 0.0f}));
    CHECK(outputs[1].data[0] == 3.0f);
    CHECK(outputs[1].data[1] == static_cast<float>(std::numeric_limits<std::int64_t>::max()));
    CHECK((outputs[2].data == std::vector<float>{1.0f, 0.0f}));
    CHECK((outputs[3].data == std::vector<float>{127.0f, -3.0f}));

    const float* data = outputs[0].data.data();
    CHECK(backend.infer(inputs, &outputs).ok());
    CHECK(outputs[0].data.data() == data);  // 不重新分配

    const auto rejects = [&](std::size_t index, oi::Tensor tensor) {
        std::vector<oi::Tensor> bad = inputs;
        bad[index] = std::move(tensor);
        return backend.infer(bad, &outputs).code() == StatusCode::kInvalidArgument;
    };
    CHECK(rejects(0, {"y", {1, 3}, {1, 2, 3}}));
    CHECK(rejects(0, {"x", {2, 3}, {1, 2, 3, 4, 5, 6}}));
    CHECK(rejects(0, {"x", {3}, {1, 2, 3}}));
    CHECK(rejects(0, {"x", {1, 3}, {1, 2}}));
    CHECK(rejects(1, {"id", {2}, {1, std::numeric_limits<float>::quiet_NaN()}}));
    CHECK(backend.infer({}, &outputs).code() == StatusCode::kInvalidArgument);
    CHECK(backend.infer(inputs, nullptr).code() == StatusCode::kInvalidArgument);

    g_fake.run_status = {StatusCode::kInternal, "GPU error"};
    CHECK(contains(backend.infer(inputs, &outputs).message(), "GPU error"));
    g_fake.run_status = Status::Ok();
    CHECK(backend.infer(inputs, &outputs).ok());
}

// ---------- 存编译结果的目录 ----------

void testCache() {
    Setup s;
    const EngineCache cache((s.dir / "c").u8string());
    std::string data = "x";
    CHECK(!cache.read("a", &data) && data.empty());
    const std::string big(100000, 'b');
    CHECK(cache.write("a", "").ok() && cache.write("b", big).ok());
    CHECK(cache.read("a", &data) && data.empty());
    CHECK(cache.read("b", &data) && data == big);
    CHECK(cache.write("b", "new").ok());
    CHECK(cache.read("b", &data) && data == "new");
    cache.remove("b");
    cache.remove("b");
    CHECK(!cache.read("b", &data));

    // 断电写了一半
    CHECK(cache.write("cut", big).ok());
    for (const auto& entry : fs::directory_iterator(s.dir / "c")) {
        if (entry.file_size() > 1000) fs::resize_file(entry.path(), entry.file_size() / 2);
    }
    CHECK(!cache.read("cut", &data) && data.empty());

    // 超了先删最久没用的，刚读过的留着；别的文件不碰
    const EngineCache full((s.dir / "full").u8string());
    for (const char* key : {"1", "2", "3"}) CHECK(full.write(key, big).ok());
    const auto now = fs::file_time_type::clock::now();
    for (const auto& entry : fs::directory_iterator(s.dir / "full")) {
        fs::last_write_time(entry.path(), now - std::chrono::hours(5));
    }
    std::ofstream(s.dir / "full" / "readme.txt") << "keep";
    CHECK(full.read("2", &data));
    full.prune(150000);
    CHECK(full.read("2", &data) && !full.read("1", &data) && !full.read("3", &data));
    CHECK(fs::exists(s.dir / "full" / "readme.txt"));

    CHECK(fingerprint("a") != fingerprint("b"));
    CHECK(fingerprint(std::string(16, '\0')) != fingerprint(std::string(17, '\0')));
    CHECK(fingerprint(big).size() == 32 && fingerprint(big) == fingerprint(big));
}

}  // namespace

int main() {
    testInfo();
    testAvailable();
    testDisabledDoesNotLoadRuntime();
    testRuntimeInstalledLater();
    testDevices();
    testSelectBackend();
    testArguments();
    testEngineIsCached();
    testStaticShapes();
    testUnusableCacheIsRebuilt();
    testErrors();
    testInfer();
    testCache();
    if (g_failures == 0) std::cout << "infer.tensorrt tests passed\n";
    return g_failures;
}
