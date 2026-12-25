// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 零依赖的测试程序。退出码 = 失败的检查数。
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "oi/license_policy.h"
#include "oi/platform.h"
#include "oi/plugin_api.h"
#include "oi/plugin_loader.h"

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

class FakeOp : public oi::IOperator {
public:
    static std::string license;
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "test.fake_" + license;
        i.license = license;
        return i;
    }
    oi::Status init(const oi::Params&) override { return oi::Status::Ok(); }
    oi::Status run(oi::Context&, const std::vector<std::string>&,
                   const std::vector<std::string>&) override {
        return oi::Status::Ok();
    }
};
std::string FakeOp::license;
std::unique_ptr<oi::IOperator> makeFake() { return std::make_unique<FakeOp>(); }

void testLicensePolicy() {
    using oi::evaluateLicense;
    using oi::LicenseDecision;
    CHECK(evaluateLicense("Apache-2.0") == LicenseDecision::kAllowed);
    CHECK(evaluateLicense("BSD-2-Clause") == LicenseDecision::kAllowed);
    CHECK(evaluateLicense("MIT AND BSD-3-Clause") == LicenseDecision::kAllowed);
    CHECK(evaluateLicense("GPL-3.0-only OR MIT") == LicenseDecision::kAllowed);
    CHECK(evaluateLicense("LGPL-2.1-or-later") == LicenseDecision::kAllowedDynamicOnly);
    CHECK(evaluateLicense("AGPL-3.0-only") == LicenseDecision::kDenied);
    CHECK(evaluateLicense("GPL-3.0-or-later") == LicenseDecision::kDenied);
    CHECK(evaluateLicense("CC-BY-NC-SA-4.0") == LicenseDecision::kDenied);
    CHECK(evaluateLicense("Apache-2.0 AND AGPL-3.0-only") == LicenseDecision::kDenied);
    CHECK(evaluateLicense("") == LicenseDecision::kDenied);
    CHECK(evaluateLicense("LicenseRef-Roboflow-PML-1.0") == LicenseDecision::kDenied);
    // OpenCV 的 PNG、JPEG 编解码库，以及形状匹配插件要声明的组合许可证。
    CHECK(evaluateLicense("libpng-2.0") == LicenseDecision::kAllowed);
    CHECK(evaluateLicense("IJG AND BSD-3-Clause AND Zlib") == LicenseDecision::kAllowed);
    CHECK(evaluateLicense("Apache-2.0 AND BSD-2-Clause AND BSD-3-Clause AND MIT AND Zlib AND "
                          "MPL-2.0") == LicenseDecision::kAllowed);
    // infer.tensorrt（任务 033）要声明的组合许可证。
    CHECK(evaluateLicense("Apache-2.0 AND LicenseRef-NVIDIA-TensorRT-RTX") ==
          LicenseDecision::kAllowed);
    // Aravis 是 LGPL-2.0-or-later；链接 Aravis 的相机驱动插件要声明的组合许可证（含 GLib 等）。
    CHECK(evaluateLicense("LGPL-2.0-or-later") == LicenseDecision::kAllowedDynamicOnly);
    CHECK(evaluateLicense("LGPL-2.0-only") == LicenseDecision::kDenied);
    CHECK(evaluateLicense("Apache-2.0 AND LGPL-2.0-or-later AND LGPL-2.1-or-later AND "
                          "LGPL-2.1-only AND MIT AND BSD-3-Clause AND Zlib") ==
          LicenseDecision::kAllowedDynamicOnly);
    // acquire.gentl（任务 043）加载相机厂商的驱动。
    CHECK(evaluateLicense("Apache-2.0 AND LGPL-2.0-or-later AND LicenseRef-GenTL-Producer") ==
          LicenseDecision::kAllowedDynamicOnly);
    // Python 算子（任务 045）：用户自己写的脚本。脚本声明了不许可的许可证照样拒绝。
    CHECK(evaluateLicense("LicenseRef-User-Script") == LicenseDecision::kAllowed);
    CHECK(evaluateLicense("LicenseRef-User-Script AND AGPL-3.0-only") == LicenseDecision::kDenied);
    // 随安装包带的 numpy 里有 GCC 的运行库。只认带例外条款的这一种写法，GPL 本身照旧不行。
    CHECK(evaluateLicense("BSD-3-Clause AND GPL-3.0-or-later WITH GCC-exception-3.1") ==
          LicenseDecision::kAllowed);
    CHECK(evaluateLicense("GPL-3.0-or-later WITH Classpath-exception-2.0") ==
          LicenseDecision::kDenied);
}

void testContext() {
    oi::Context ctx;
    ctx.set("a.count", std::int64_t{42});
    CHECK(ctx.has("a.count"));
    CHECK(ctx.get<std::int64_t>("a.count") != nullptr);
    CHECK(*ctx.get<std::int64_t>("a.count") == 42);
    CHECK(ctx.get<double>("a.count") == nullptr);  // 类型不对
    CHECK(ctx.get<std::int64_t>("missing") == nullptr);
    CHECK(ctx.find("a.count") != nullptr && ctx.find("a.count")->index() == 2);
    CHECK(ctx.find("missing") == nullptr);

    // 覆盖 Line2D 与 Circle2D 集合在 Context 中的存取及 ABI 版本号递增。
    CHECK(OI_PLUGIN_ABI_VERSION == 12);
    oi::Line2D line;
    line.p1_px = {10.5, 20.25};
    line.p2_px = {110.5, 20.25};
    line.p1_mm = {5.25, 10.125};
    line.p2_mm = {55.25, 10.125};
    line.has_physical = true;
    line.rms = 0.015;
    line.score = 0.95;
    ctx.set("fit.lines", std::vector<oi::Line2D>{line});
    const auto* lines = ctx.get<std::vector<oi::Line2D>>("fit.lines");
    CHECK(lines != nullptr && lines->size() == 1);
    if (lines && lines->size() == 1) {
        CHECK(lines->front().p1_px.x == 10.5 && lines->front().p2_px.x == 110.5);
        CHECK(lines->front().has_physical && lines->front().p2_mm.x == 55.25);
        CHECK(lines->front().rms == 0.015 && lines->front().score == 0.95);
    }
    CHECK(ctx.get<std::vector<oi::Circle2D>>("fit.lines") == nullptr);

    oi::Circle2D circle;
    circle.center_px = {200.5, 150.25};
    circle.radius_px = 60.4;
    circle.center_mm = {100.25, 75.125};
    circle.radius_mm = 30.2;
    circle.has_physical = true;
    circle.rms = 0.02;
    circle.score = 0.9;
    ctx.set("fit.circles", std::vector<oi::Circle2D>{circle});
    const auto* circles = ctx.get<std::vector<oi::Circle2D>>("fit.circles");
    CHECK(circles != nullptr && circles->size() == 1);
    if (circles && circles->size() == 1) {
        CHECK(circles->front().center_px.x == 200.5 && circles->front().radius_px == 60.4);
        CHECK(circles->front().has_physical && circles->front().radius_mm == 30.2);
        CHECK(circles->front().rms == 0.02 && circles->front().score == 0.9);
    }
    CHECK(ctx.get<std::vector<oi::Line2D>>("fit.circles") == nullptr);
}

void testRegistryLicenseGate() {
    oi::Registry reg;
    FakeOp::license = "Apache-2.0";
    CHECK(reg.add(&makeFake).ok());
    CHECK(reg.add(&makeFake).code() == oi::StatusCode::kAlreadyExists);
    FakeOp::license = "AGPL-3.0-only";
    CHECK(reg.add(&makeFake).code() == oi::StatusCode::kPermissionDenied);
    CHECK(reg.list().size() == 1);
}

// 参数可选值（ParamDef::choices）的写法不对时 Registry::add 拒绝。kind 选一种写法。
class ChoicesOp : public oi::IOperator {
public:
    static int kind;
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "test.choices_" + std::to_string(kind);
        i.license = "Apache-2.0";
        oi::ParamDef mode{"mode", "", std::string("fast"), 0, 0, "", "", {{"fast"}, {"fine"}}};
        if (kind == 1) mode.default_value = std::string("slow");  // 默认值不在可选值里
        if (kind == 2) mode.choices.push_back({"fast", "重复"});  // 值重复
        if (kind == 3) mode.default_value = std::int64_t{1};      // 不是字符串参数
        i.params = {mode};
        return i;
    }
    oi::Status init(const oi::Params&) override { return oi::Status::Ok(); }
    oi::Status run(oi::Context&, const std::vector<std::string>&,
                   const std::vector<std::string>&) override {
        return oi::Status::Ok();
    }
};
int ChoicesOp::kind = 0;
std::unique_ptr<oi::IOperator> makeChoices() { return std::make_unique<ChoicesOp>(); }

void testRegistryParamChoices() {
    oi::Registry reg;
    ChoicesOp::kind = 0;
    CHECK(reg.add(&makeChoices).ok());
    const char* expected[] = {"", "default value \"slow\" is not one of the choices",
                              "duplicate choice \"fast\"",
                              "choices are only for string parameters"};
    for (int kind = 1; kind <= 3; ++kind) {
        ChoicesOp::kind = kind;
        const oi::Status st = reg.add(&makeChoices);
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
        CHECK(st.message().find("parameter 'mode': ") != std::string::npos &&
              st.message().find(expected[kind]) != std::string::npos);
    }
    CHECK(reg.list().size() == 1);
}

// 带自己数据的算子：工厂是带捕获的 lambda，Python 算子就是这样注册的（任务 045）。
class ScriptedOp : public oi::IOperator {
public:
    ScriptedOp(std::string version, std::string license)
        : version_(std::move(version)), license_(std::move(license)) {}
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "python.scripted";
        i.version = version_;
        i.license = license_;
        return i;
    }
    oi::Status init(const oi::Params&) override { return oi::Status::Ok(); }
    oi::Status run(oi::Context&, const std::vector<std::string>&,
                   const std::vector<std::string>&) override {
        return oi::Status::Ok();
    }

private:
    std::string version_;
    std::string license_;
};

oi::OperatorFactory scripted(const std::string& version,
                             const std::string& license = "LicenseRef-User-Script") {
    return [version, license] { return std::make_unique<ScriptedOp>(version, license); };
}

// 运行时换掉、去掉算子：以前造出来的实例照旧能用。
void testRegistryReplaceAndRemove() {
    oi::Registry reg;
    CHECK(reg.create("python.scripted") == nullptr);
    CHECK(reg.replace(scripted("1")).ok());  // 没有就加上
    CHECK(reg.add(scripted("2")).code() == oi::StatusCode::kAlreadyExists);

    const std::unique_ptr<oi::IOperator> old = reg.create("python.scripted");
    CHECK(old != nullptr && old->info().version == "1");
    CHECK(reg.replace(scripted("2")).ok());
    CHECK(reg.list().size() == 1 && reg.list().front().version == "2");
    const std::unique_ptr<oi::IOperator> renewed = reg.create("python.scripted");
    CHECK(renewed != nullptr && renewed->info().version == "2");
    CHECK(old != nullptr && old->info().version == "1");

    // 检查不通过时原来的照旧。
    CHECK(reg.replace(scripted("3", "AGPL-3.0-only")).code() == oi::StatusCode::kPermissionDenied);
    CHECK(reg.replace(nullptr).code() == oi::StatusCode::kInvalidArgument);
    CHECK(reg.list().size() == 1 && reg.list().front().version == "2");

    CHECK(reg.remove("python.scripted"));
    CHECK(!reg.remove("python.scripted"));
    CHECK(reg.create("python.scripted") == nullptr && reg.list().empty());
    CHECK(renewed != nullptr && renewed->info().version == "2");
}

// 一个线程不停地换、删，别的线程同时造实例、列出来。
void testRegistryConcurrentUse() {
    oi::Registry reg;
    FakeOp::license = "Apache-2.0";
    CHECK(reg.add(&makeFake).ok());
    std::atomic<bool> stop{false};
    std::atomic<int> bad{0};
    std::vector<std::thread> readers;
    for (int i = 0; i < 3; ++i) {
        readers.emplace_back([&] {
            while (!stop) {
                const auto op = reg.create("python.scripted");
                if (op && op->info().name != "python.scripted") ++bad;
                const std::size_t count = reg.list().size();
                if (count < 1 || count > 2) ++bad;
            }
        });
    }
    for (int i = 0; i < 500; ++i) {
        if (!reg.replace(scripted(std::to_string(i))).ok()) ++bad;
        if (i % 5 == 4 && !reg.remove("python.scripted")) ++bad;
    }
    stop = true;
    for (std::thread& t : readers) t.join();
    CHECK(bad == 0);
    CHECK(reg.list().size() == 1);
}

// ---------- 推理后端 ----------

// 假的推理后端。模板参数选 kFakeBackends 里的一组元数据。
struct FakeBackendSpec {
    const char* name;
    int priority;
    bool available;
    const char* license;
};
constexpr FakeBackendSpec kFakeBackends[] = {
    {"infer.fast", 300, false, "Apache-2.0"},   // 0：优先级最高，但本机不可用
    {"infer.mid", 200, true, "MIT"},            // 1
    {"infer.slow", 100, true, "Apache-2.0"},    // 2
    {"infer.also_mid", 200, true, "MIT"},       // 3：和 infer.mid 同优先级，名字靠前
    {"infer.agpl", 50, true, "AGPL-3.0-only"},  // 4：许可证不允许
    {"fake.bad_name", 10, true, "MIT"},         // 5：名字不以 "infer." 开头
    {"infer.", 10, true, "MIT"},                // 6：只有前缀
};

class FakeBackend : public oi::IInferenceBackend {
public:
    explicit FakeBackend(const FakeBackendSpec& spec) : spec_(spec) {}
    oi::BackendInfo info() const override {
        oi::BackendInfo i;
        i.name = spec_.name;
        i.version = "0.0.1";
        i.license = spec_.license;
        i.priority = spec_.priority;
        return i;
    }
    bool available() const override { return spec_.available; }
    oi::Status load(const oi::ModelSpec&) override { return oi::Status::Ok(); }
    std::vector<oi::TensorDesc> inputs() const override { return {}; }
    std::vector<oi::TensorDesc> outputs() const override { return {}; }
    oi::Status infer(const std::vector<oi::Tensor>&, std::vector<oi::Tensor>*) override {
        return oi::Status::Ok();
    }

private:
    FakeBackendSpec spec_;
};

template <int I>
std::unique_ptr<oi::IInferenceBackend> makeFakeBackend() {
    return std::make_unique<FakeBackend>(kFakeBackends[I]);
}
std::unique_ptr<oi::IInferenceBackend> makeNullBackend() { return nullptr; }
std::unique_ptr<oi::IInferenceBackend> makeThrowingBackend() {
    throw std::runtime_error("driver crashed");
}

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

std::vector<std::string> backendNames(const oi::Registry& reg) {
    std::vector<std::string> names;
    for (const auto& info : reg.listBackends()) names.push_back(info.name);
    return names;
}

void testBackendRegistry() {
    using oi::StatusCode;
    oi::Registry reg;
    std::unique_ptr<oi::IInferenceBackend> backend;

    // 还没有注册任何后端。
    CHECK(reg.listBackends().empty());
    oi::Status st = reg.createBackend("auto", &backend);
    CHECK(st.code() == StatusCode::kUnavailable &&
          contains(st.message(), "no inference backend is registered"));
    CHECK(reg.createBackend("infer.mid", &backend).code() == StatusCode::kNotFound);
    CHECK(reg.createBackend("auto", nullptr).code() == StatusCode::kInvalidArgument);

    // 工厂有问题的后端注册不上。
    CHECK(reg.addBackend(nullptr).code() == StatusCode::kInvalidArgument);
    CHECK(reg.addBackend(&makeNullBackend).code() == StatusCode::kInvalidArgument);
    st = reg.addBackend(&makeThrowingBackend);
    CHECK(st.code() == StatusCode::kInternal && contains(st.message(), "driver crashed"));

    // 只有一个后端且本机不可用："auto" 和按名字创建都返回 kUnavailable，错误信息里有后端名。
    CHECK(reg.addBackend(&makeFakeBackend<0>).ok());
    st = reg.createBackend("auto", &backend);
    CHECK(st.code() == StatusCode::kUnavailable && contains(st.message(), "infer.fast"));
    CHECK(backend == nullptr);
    st = reg.createBackend("infer.fast", &backend);
    CHECK(st.code() == StatusCode::kUnavailable && contains(st.message(), "not available"));
    CHECK(backend == nullptr);

    CHECK(reg.addBackend(&makeFakeBackend<1>).ok());
    CHECK(reg.addBackend(&makeFakeBackend<2>).ok());
    CHECK(reg.addBackend(&makeFakeBackend<3>).ok());
    CHECK(reg.addBackend(&makeFakeBackend<1>).code() == StatusCode::kAlreadyExists);
    CHECK(reg.addBackend(&makeFakeBackend<4>).code() == StatusCode::kPermissionDenied);
    CHECK(reg.addBackend(&makeFakeBackend<5>).code() == StatusCode::kInvalidArgument);
    CHECK(reg.addBackend(&makeFakeBackend<6>).code() == StatusCode::kInvalidArgument);

    // 按优先级从高到低，同优先级按名字。
    CHECK((backendNames(reg) ==
           std::vector<std::string>{"infer.fast", "infer.also_mid", "infer.mid", "infer.slow"}));
    const auto infos = reg.listBackends();
    CHECK(infos.size() == 4 && infos[3].priority == 100 && infos[3].license == "Apache-2.0" &&
          infos[3].version == "0.0.1");

    // "auto" 跳过不可用的 infer.fast，选 infer.also_mid。
    st = reg.createBackend("auto", &backend);
    CHECK(st.ok());
    CHECK(backend != nullptr && backend->info().name == "infer.also_mid");
    CHECK(reg.createBackend("infer.slow", &backend).ok());
    CHECK(backend != nullptr && backend->info().name == "infer.slow");

    // 失败时 *out 被清空；被拒绝注册的后端也找不到。
    st = reg.createBackend("infer.nope", &backend);
    CHECK(st.code() == StatusCode::kNotFound && contains(st.message(), "infer.nope"));
    CHECK(backend == nullptr);
    CHECK(reg.createBackend("infer.agpl", &backend).code() == StatusCode::kNotFound);
    CHECK(reg.createBackend("", &backend).code() == StatusCode::kNotFound);

    // 注册后端不影响算子。
    CHECK(reg.list().empty());
}

// ---------- 相机驱动 ----------

// 假的相机：一种参数 TriggerMode（"On"/"Off"），一种命令 TriggerSoftware，每帧是 4×2 的 U8 图。
class FakeCamera : public oi::ICamera {
public:
    explicit FakeCamera(oi::CameraDeviceInfo device) : device_(std::move(device)) {}
    oi::CameraDeviceInfo device() const override { return device_; }
    oi::Status setFeature(const std::string& name, const std::string& value) override {
        if (name != "TriggerMode") return {oi::StatusCode::kNotFound, "no feature " + name};
        if (value != "On" && value != "Off") {
            return {oi::StatusCode::kInvalidArgument, "bad TriggerMode " + value};
        }
        trigger_mode_ = value;
        return oi::Status::Ok();
    }
    oi::Status getFeature(const std::string& name, std::string* value) override {
        if (name != "TriggerMode") return {oi::StatusCode::kNotFound, "no feature " + name};
        *value = trigger_mode_;
        return oi::Status::Ok();
    }
    oi::Status executeCommand(const std::string& name) override {
        if (name != "TriggerSoftware") return {oi::StatusCode::kNotFound, "no command " + name};
        ++pending_triggers_;
        return oi::Status::Ok();
    }
    oi::Status start() override {
        if (started_) return {oi::StatusCode::kFailedPrecondition, "already started"};
        started_ = true;
        return oi::Status::Ok();
    }
    oi::Status stop() override {
        started_ = false;
        return oi::Status::Ok();
    }
    oi::Status grab(int /*timeout_ms*/, oi::Frame* out) override {
        if (!started_) return {oi::StatusCode::kFailedPrecondition, "acquisition not started"};
        if (trigger_mode_ == "On") {
            if (pending_triggers_ == 0) {
                return {oi::StatusCode::kDeadlineExceeded, "no frame within timeout"};
            }
            --pending_triggers_;
        }
        out->image = oi::Image::allocate(4, 2, 1, oi::PixelDepth::kU8);
        out->image.camera_id = device_.id;
        out->image.timestamp_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch())
                                      .count();
        out->frame_id = ++frame_count_;
        out->device_timestamp = frame_count_ * 1000;
        return oi::Status::Ok();
    }

private:
    oi::CameraDeviceInfo device_;
    std::string trigger_mode_ = "Off";
    int pending_triggers_ = 0;
    bool started_ = false;
    std::uint64_t frame_count_ = 0;
};

// 假的相机驱动。模板参数选 kFakeCameraDrivers 里的一组元数据。
struct FakeCameraDriverSpec {
    const char* name;
    bool available;
    const char* license;
};
constexpr FakeCameraDriverSpec kFakeCameraDrivers[] = {
    {"acquire.sim", true, "Apache-2.0"},                         // 0
    {"acquire.gige", true, "Apache-2.0 AND LGPL-2.1-or-later"},  // 1：LGPL 只能动态链接，可以注册
    {"acquire.offline", false, "MIT"},                           // 2：本机不可用
    {"acquire.gpl", true, "GPL-3.0-only"},                       // 3：许可证不允许
    {"camera.bad_name", true, "MIT"},  // 4：名字不以 "acquire." 开头
    {"acquire.", true, "MIT"},         // 5：只有前缀
};

class FakeCameraDriver : public oi::ICameraDriver {
public:
    explicit FakeCameraDriver(const FakeCameraDriverSpec& spec) : spec_(spec) {}
    oi::CameraDriverInfo info() const override {
        oi::CameraDriverInfo i;
        i.name = spec_.name;
        i.version = "0.0.1";
        i.license = spec_.license;
        i.summary = "fake camera driver for tests";
        return i;
    }
    bool available() const override { return spec_.available; }
    oi::Status enumerate(std::vector<oi::CameraDeviceInfo>* out) override {
        out->clear();
        out->push_back(simDevice());
        return oi::Status::Ok();
    }
    oi::Status open(const oi::CameraOpenSpec& spec, std::unique_ptr<oi::ICamera>* out) override {
        out->reset();
        if (spec.buffer_count < 0) {
            return {oi::StatusCode::kInvalidArgument, "buffer_count must not be negative"};
        }
        for (const auto& kv : spec.options) {
            if (kv.first.rfind("sim.", 0) == 0 && kv.first != "sim.pattern") {
                return {oi::StatusCode::kInvalidArgument, "unknown option " + kv.first};
            }
        }
        if (spec.id != simDevice().id) {
            return {oi::StatusCode::kNotFound, "no camera '" + spec.id + "'"};
        }
        *out = std::make_unique<FakeCamera>(simDevice());
        return oi::Status::Ok();
    }

private:
    static oi::CameraDeviceInfo simDevice() {
        oi::CameraDeviceInfo d;
        d.id = "Sim-Cam-0001";
        d.vendor = "Sim";
        d.model = "Cam";
        d.serial = "0001";
        d.transport = "sim";
        return d;
    }
    FakeCameraDriverSpec spec_;
};

template <int I>
std::unique_ptr<oi::ICameraDriver> makeFakeCameraDriver() {
    return std::make_unique<FakeCameraDriver>(kFakeCameraDrivers[I]);
}
std::unique_ptr<oi::ICameraDriver> makeNullCameraDriver() { return nullptr; }
std::unique_ptr<oi::ICameraDriver> makeThrowingCameraDriver() {
    throw std::runtime_error("sdk crashed");
}

void testCameraDriverRegistry() {
    using oi::StatusCode;
    oi::Registry reg;
    std::unique_ptr<oi::ICameraDriver> driver;

    CHECK(reg.listCameraDrivers().empty());
    oi::Status st = reg.createCameraDriver("acquire.sim", &driver);
    CHECK(st.code() == StatusCode::kNotFound && contains(st.message(), "acquire.sim"));
    CHECK(reg.createCameraDriver("acquire.sim", nullptr).code() == StatusCode::kInvalidArgument);

    // 工厂有问题的驱动注册不上。
    CHECK(reg.addCameraDriver(nullptr).code() == StatusCode::kInvalidArgument);
    CHECK(reg.addCameraDriver(&makeNullCameraDriver).code() == StatusCode::kInvalidArgument);
    st = reg.addCameraDriver(&makeThrowingCameraDriver);
    CHECK(st.code() == StatusCode::kInternal && contains(st.message(), "sdk crashed"));

    CHECK(reg.addCameraDriver(&makeFakeCameraDriver<0>).ok());
    CHECK(reg.addCameraDriver(&makeFakeCameraDriver<1>).ok());
    CHECK(reg.addCameraDriver(&makeFakeCameraDriver<2>).ok());
    CHECK(reg.addCameraDriver(&makeFakeCameraDriver<0>).code() == StatusCode::kAlreadyExists);
    st = reg.addCameraDriver(&makeFakeCameraDriver<3>);
    CHECK(st.code() == StatusCode::kPermissionDenied && contains(st.message(), "acquire.gpl"));
    CHECK(reg.addCameraDriver(&makeFakeCameraDriver<4>).code() == StatusCode::kInvalidArgument);
    CHECK(reg.addCameraDriver(&makeFakeCameraDriver<5>).code() == StatusCode::kInvalidArgument);

    // 按名字排序。
    const auto infos = reg.listCameraDrivers();
    CHECK(infos.size() == 3);
    if (infos.size() == 3) {
        CHECK(infos[0].name == "acquire.gige" && infos[1].name == "acquire.offline" &&
              infos[2].name == "acquire.sim");
        CHECK(infos[2].version == "0.0.1" && infos[2].license == "Apache-2.0" &&
              !infos[2].summary.empty());
    }

    // 不可用的驱动返回 kUnavailable，*out 被清空；被拒绝注册的驱动找不到。
    CHECK(reg.createCameraDriver("acquire.sim", &driver).ok() && driver != nullptr);
    st = reg.createCameraDriver("acquire.offline", &driver);
    CHECK(st.code() == StatusCode::kUnavailable && contains(st.message(), "acquire.offline"));
    CHECK(driver == nullptr);
    CHECK(reg.createCameraDriver("acquire.gpl", &driver).code() == StatusCode::kNotFound);
    CHECK(reg.createCameraDriver("", &driver).code() == StatusCode::kNotFound);

    // 注册相机驱动不影响算子和推理后端。
    CHECK(reg.list().empty() && reg.listBackends().empty());
}

// 按 camera.h 写的典型用法走一遍：枚举、打开、配置、软件触发、取图。
void testCameraUsage() {
    using oi::StatusCode;
    oi::Registry reg;
    CHECK(reg.addCameraDriver(&makeFakeCameraDriver<0>).ok());
    std::unique_ptr<oi::ICameraDriver> driver;
    CHECK(reg.createCameraDriver("acquire.sim", &driver).ok());
    if (!driver) return;

    std::vector<oi::CameraDeviceInfo> devices(3);
    CHECK(driver->enumerate(&devices).ok());
    CHECK(devices.size() == 1 && devices[0].transport == "sim");
    if (devices.empty()) return;

    oi::CameraOpenSpec spec;
    spec.id = "Sim-Cam-9999";
    std::unique_ptr<oi::ICamera> camera;
    CHECK(driver->open(spec, &camera).code() == StatusCode::kNotFound && camera == nullptr);
    spec.id = devices[0].id;
    spec.buffer_count = -1;
    CHECK(driver->open(spec, &camera).code() == StatusCode::kInvalidArgument);
    spec.buffer_count = 4;
    spec.options["sim.nope"] = "1";
    CHECK(driver->open(spec, &camera).code() == StatusCode::kInvalidArgument);
    spec.options.clear();
    spec.options["sim.pattern"] = "ramp";
    spec.options["aravis.packet_resend"] = "false";  // 别的驱动的选项忽略
    CHECK(driver->open(spec, &camera).ok() && camera != nullptr);
    if (!camera) return;
    driver.reset();  // 相机可以比驱动对象活得久

    CHECK(camera->device().id == "Sim-Cam-0001");
    CHECK(camera->setFeature("Gain", "2").code() == StatusCode::kNotFound);
    CHECK(camera->setFeature("TriggerMode", "Maybe").code() == StatusCode::kInvalidArgument);
    CHECK(camera->setFeature("TriggerMode", "On").ok());
    std::string value;
    CHECK(camera->getFeature("TriggerMode", &value).ok() && value == "On");
    // 没有实现取范围的驱动。
    oi::CameraFeatureRange range;
    CHECK(camera->getFeatureRange("ExposureTime", &range).code() ==
          oi::StatusCode::kFailedPrecondition);

    oi::Frame frame;
    CHECK(camera->grab(10, &frame).code() == StatusCode::kFailedPrecondition);
    CHECK(camera->start().ok());
    CHECK(camera->start().code() == StatusCode::kFailedPrecondition);
    // 触发模式下没有触发：超时是正常情况。
    CHECK(camera->grab(0, &frame).code() == StatusCode::kDeadlineExceeded);
    CHECK(camera->executeCommand("TriggerSoftware").ok());
    CHECK(camera->grab(1000, &frame).ok());
    CHECK(frame.frame_id == 1 && frame.image.width == 4 && frame.image.height == 2);
    CHECK(frame.image.camera_id == "Sim-Cam-0001" && frame.image.timestamp_ns > 0);
    const oi::Image kept = frame.image;
    CHECK(camera->stop().ok() && camera->stop().ok());
    camera.reset();
    CHECK(!kept.empty());  // 相机析构以后，交出的图仍然有效
}

// 插件依赖的动态库和插件放在同一个目录（例如相机驱动插件旁边的 Aravis、GLib），加载器要能找到它。
// Windows 默认只在程序目录、系统目录和 PATH 里找依赖的 DLL，所以加载器要用 oi::loadLibrary 的规则。
void testPluginDependencyNextToPlugin() {
#ifdef OI_TEST_DEP_PLUGIN_PATH
    namespace fs = std::filesystem;
    const fs::path plugin = fs::u8path(OI_TEST_DEP_PLUGIN_PATH);
    const fs::path dependency = fs::u8path(OI_TEST_DEP_LIBRARY_PATH);
    // 前提：依赖库和插件在同一个目录，不在测试程序的目录里。
    static const char kAnchor = 0;
    const fs::path program_dir = fs::u8path(oi::modulePath(&kAnchor)).parent_path();
    std::error_code ec;
    CHECK(fs::equivalent(plugin.parent_path(), dependency.parent_path(), ec) && !ec);
    CHECK(!fs::equivalent(program_dir, dependency.parent_path(), ec) && !ec);

    oi::Registry reg;
    oi::PluginLoader loader;
    const oi::Status st = loader.load(OI_TEST_DEP_PLUGIN_PATH, reg);
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(st.ok());
#endif
}

void testPluginDirectoryScan() {
#ifdef OI_TEST_PLUGIN_DIR
    // 用来发现构建（oi_add_plugin）和加载器之间的文件名不一致。
    oi::Registry reg;
    oi::PluginLoader loader;
    auto failures = loader.loadDirectory(OI_TEST_PLUGIN_DIR, reg);
    for (const auto& st : failures) std::cerr << st.message() << "\n";
    CHECK(failures.empty());
    CHECK(reg.create("example.threshold_count") != nullptr);
#endif
}

void testPluginLoad() {
#ifdef OI_TEST_PLUGIN_PATH
    oi::Registry reg;
    oi::PluginLoader loader;
    oi::Status st = loader.load(OI_TEST_PLUGIN_PATH, reg);
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(st.ok());
    auto op = reg.create("example.threshold_count");
    CHECK(op != nullptr);
    if (!op) return;
    CHECK(op->init({{"threshold", std::int64_t{100}}, {"max_count", std::int64_t{10}}}).ok());

    oi::Image img = oi::Image::allocate(8, 4, 1, oi::PixelDepth::kU8);
    for (int i = 0; i < 6; ++i) img.data[i] = 200;  // 6 个亮像素
    oi::Context ctx;
    ctx.set("cam.image", img);
    CHECK(op->run(ctx, {"cam.image"}, {"thr.measurements"}).ok());
    const auto* ms = ctx.get<std::vector<oi::Measurement>>("thr.measurements");
    CHECK(ms != nullptr && ms->size() == 1);
    if (ms && !ms->empty()) {
        CHECK(ms->front().value == 6.0);
        CHECK(ms->front().verdict == oi::Verdict::kPass);
    }
#endif
}
}  // namespace

int main() {
    testLicensePolicy();
    testContext();
    testRegistryLicenseGate();
    testRegistryParamChoices();
    testRegistryReplaceAndRemove();
    testRegistryConcurrentUse();
    testBackendRegistry();
    testCameraDriverRegistry();
    testCameraUsage();
    testPluginLoad();
    testPluginDependencyNextToPlugin();
    testPluginDirectoryScan();
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
