// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli_live（LiveRunner、overallVerdict）单元测试（只依赖核心与示例插件，不依赖 OpenCV /
// Aravis）。 在测试内注册可脚本化的假相机驱动 acquire.fake_live，覆盖：
// 1. overallVerdict 纯函数规则；
// 2. 启动参数与流程校验、后一工位设参失败时关闭先前已打开的相机；
// 3. 正常出图 N 次的判定（PASS / FAIL / NONE）、零拷贝图像共享与区间/全程统计；
// 4. grab() 超时不计错，帧号跳号与 65535 -> 1 回绕丢帧计数；
// 5. kUnavailable 断线按间隔重连、重连设参失败计数、重连成功后按顺序重设参数且跨断线不误算丢帧；
// 6. 启动时 open() 失败不退出（发 kWaiting），后续相机上线后开始检测且首次连上不计重连；
// 7. 软件触发按间隔发送、落后不补发（下次定在“现在 + 间隔”）；
// 8. 停止请求在 grab_timeout_ms 余量内生效，以及在长重连等待期间快速退出；
// 9. 流程出错（U16 图传给只收 U8 的 example.threshold_count）计数且工位继续运行；
// 10. 双工位并发运行 + 主线程并发读统计（适合在 TSan / ASan 下压测）；
// 11. collect_outputs 时 CycleResult 带上流程输出。
// 退出码 = 失败的检查数。
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "live_runner.h"
#include "oi/camera.h"
#include "oi/plugin_loader.h"
#include "oi/registry.h"
#include "oi/station.h"

#ifndef OI_TEST_PLUGIN_PATH
#error "OI_TEST_PLUGIN_PATH must be defined by CMake"
#endif
#ifndef OI_CLI_TEST_DATA_DIR
#error "OI_CLI_TEST_DATA_DIR must be defined by CMake"
#endif

namespace {

using SteadyClock = std::chrono::steady_clock;

std::atomic<int> g_failures{0};

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            g_failures.fetch_add(1, std::memory_order_relaxed);                        \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

std::int64_t steadyNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               SteadyClock::now().time_since_epoch())
        .count();
}

// 轮询等待条件成立或超时（不用固定 sleep 猜时间）。
bool waitUntil(const std::function<bool()>& pred, int timeout_ms = 5000) {
    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(timeout_ms);
    while (SteadyClock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

// 合成单通道 U8 图像，前 bright_pixels 个像素设为 200（> 100），其余为 0。
oi::Image makeBrightU8(int bright_pixels, std::int64_t timestamp_ns = 0) {
    oi::Image img = oi::Image::allocate(16, 16, 1, oi::PixelDepth::kU8);
    std::memset(img.data.get(), 0, img.stride * static_cast<std::size_t>(img.height));
    for (int i = 0; i < bright_pixels && i < img.width * img.height; ++i) {
        img.data[static_cast<std::size_t>(i)] = 200;
    }
    img.timestamp_ns = timestamp_ns > 0 ? timestamp_ns : steadyNowNs();
    return img;
}

// 合成单通道 U16 图像，传给只接受 U8 的 example.threshold_count 会触发流程报错。
oi::Image makeU16Image() {
    oi::Image img = oi::Image::allocate(16, 16, 1, oi::PixelDepth::kU16);
    std::memset(img.data.get(), 0, img.stride * static_cast<std::size_t>(img.height));
    img.timestamp_ns = steadyNowNs();
    return img;
}

std::string cliDataPath(const std::string& filename) {
    return (std::filesystem::u8path(OI_CLI_TEST_DATA_DIR) / filename).u8string();
}

// ---------------------------------------------------------------------------
// 可脚本化的假相机驱动（acquire.fake_live）
// ---------------------------------------------------------------------------

struct GrabAction {
    enum class Kind {
        kFrame,        // 返回一帧图像（可指定帧号与像素图）
        kTimeout,      // 真的睡满 timeout_ms 后返回 kDeadlineExceeded
        kUnavailable,  // 返回 kUnavailable（模拟相机断开）
    };
    Kind kind = Kind::kFrame;
    std::uint64_t frame_id = 0;
    oi::Image image;
    bool fresh_timestamp = true;
};

struct FakeCameraScript {
    mutable std::mutex mutex;
    int fail_open_times = 0;                // 前几次 open() 返回 kNotFound
    int fail_feature_on_open_index = -1;    // 第几次成功 open（0-based）的指定特性设参失败
    std::string fail_feature_name;          // 触发设参失败的特性名（空表示任意特性）
    bool require_software_trigger = false;  // 为 true 时必须先收到 TriggerSoftware 才吐出一帧
    bool repeat_last_frame_forever =
        false;  // 脚本播完后继续按递增帧号吐出固定帧（用于多工位/压力）
    int default_bright_pixels = 6;
    std::uint64_t next_auto_frame_id = 1;

    std::deque<GrabAction> script;

    // 观测记录（供测试断言）。
    int open_attempts = 0;
    int successful_opens = 0;
    int currently_open = 0;
    int start_calls = 0;
    int stop_calls = 0;
    int grab_calls = 0;
    int pending_triggers = 0;
    std::vector<SteadyClock::time_point> open_times;
    std::vector<std::vector<std::pair<std::string, std::string>>> feature_calls_per_open;
    std::vector<SteadyClock::time_point> trigger_times;
};

class FakeCameraBroker {
public:
    static FakeCameraBroker& instance() {
        static FakeCameraBroker broker;
        return broker;
    }

    void reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        scripts_.clear();
        driver_instances_.store(0, std::memory_order_relaxed);
    }

    std::shared_ptr<FakeCameraScript> addCamera(const std::string& id) {
        auto s = std::make_shared<FakeCameraScript>();
        std::lock_guard<std::mutex> lock(mutex_);
        scripts_[id] = s;
        return s;
    }

    std::shared_ptr<FakeCameraScript> find(const std::string& id) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = scripts_.find(id);
        return it == scripts_.end() ? nullptr : it->second;
    }

    void onDriverCreated() { driver_instances_.fetch_add(1, std::memory_order_relaxed); }
    int driverInstances() const { return driver_instances_.load(std::memory_order_relaxed); }

private:
    std::mutex mutex_;
    std::map<std::string, std::shared_ptr<FakeCameraScript>> scripts_;
    std::atomic<int> driver_instances_{0};
};

class FakeCamera final : public oi::ICamera {
public:
    FakeCamera(std::string id, std::shared_ptr<FakeCameraScript> script, int open_idx)
        : id_(std::move(id)), script_(std::move(script)), open_idx_(open_idx) {
        std::lock_guard<std::mutex> lock(script_->mutex);
        ++script_->currently_open;
        script_->feature_calls_per_open.emplace_back();
    }

    ~FakeCamera() override {
        std::lock_guard<std::mutex> lock(script_->mutex);
        --script_->currently_open;
    }

    oi::CameraDeviceInfo device() const override {
        oi::CameraDeviceInfo info;
        info.id = id_;
        info.transport = "sim";
        return info;
    }

    oi::Status setFeature(const std::string& name, const std::string& value) override {
        std::lock_guard<std::mutex> lock(script_->mutex);
        script_->feature_calls_per_open[static_cast<std::size_t>(open_idx_)].emplace_back(name,
                                                                                          value);
        if (script_->fail_feature_on_open_index == open_idx_ &&
            (script_->fail_feature_name.empty() || script_->fail_feature_name == name)) {
            return {oi::StatusCode::kInvalidArgument, "simulated setFeature failure"};
        }
        return oi::Status::Ok();
    }

    oi::Status getFeature(const std::string& /*name*/, std::string* /*value*/) override {
        return {oi::StatusCode::kNotFound, "not implemented in fake"};
    }

    oi::Status executeCommand(const std::string& name) override {
        if (name != "TriggerSoftware") {
            return {oi::StatusCode::kNotFound, "unknown command " + name};
        }
        std::lock_guard<std::mutex> lock(script_->mutex);
        script_->trigger_times.push_back(SteadyClock::now());
        ++script_->pending_triggers;
        return oi::Status::Ok();
    }

    oi::Status start() override {
        std::lock_guard<std::mutex> lock(script_->mutex);
        started_ = true;
        ++script_->start_calls;
        return oi::Status::Ok();
    }

    oi::Status stop() override {
        std::lock_guard<std::mutex> lock(script_->mutex);
        if (started_) {
            started_ = false;
            ++script_->stop_calls;
        }
        return oi::Status::Ok();
    }

    oi::Status grab(int timeout_ms, oi::Frame* out) override {
        if (out == nullptr) {
            return {oi::StatusCode::kInvalidArgument, "null frame"};
        }
        GrabAction action;
        bool has_action = false;
        bool need_trigger = false;
        bool has_trigger = false;
        bool repeat_auto = false;
        int bright_px = 6;
        std::uint64_t auto_id = 0;

        {
            std::lock_guard<std::mutex> lock(script_->mutex);
            if (!started_) {
                return {oi::StatusCode::kFailedPrecondition, "not started"};
            }
            ++script_->grab_calls;
            need_trigger = script_->require_software_trigger;
            if (need_trigger) {
                if (script_->pending_triggers > 0) {
                    --script_->pending_triggers;
                    has_trigger = true;
                }
            } else {
                has_trigger = true;
            }

            if (has_trigger) {
                if (!script_->script.empty()) {
                    action = std::move(script_->script.front());
                    script_->script.pop_front();
                    has_action = true;
                } else if (script_->repeat_last_frame_forever) {
                    repeat_auto = true;
                    bright_px = script_->default_bright_pixels;
                    auto_id = script_->next_auto_frame_id++;
                }
            }
        }

        if (!has_trigger) {
            if (timeout_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms));
            }
            return {oi::StatusCode::kDeadlineExceeded, "no software trigger"};
        }

        if (has_action) {
            if (action.kind == GrabAction::Kind::kTimeout) {
                if (timeout_ms > 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms));
                }
                return {oi::StatusCode::kDeadlineExceeded, "scripted timeout"};
            }
            if (action.kind == GrabAction::Kind::kUnavailable) {
                return {oi::StatusCode::kUnavailable, "scripted camera disconnect"};
            }
            out->frame_id = action.frame_id;
            out->image = action.image.empty() ? makeBrightU8(6) : action.image;
            if (action.fresh_timestamp) {
                out->image.timestamp_ns = steadyNowNs();
            }
            out->image.camera_id = id_;
            out->device_timestamp = 0;
            return oi::Status::Ok();
        }

        if (repeat_auto) {
            out->frame_id = auto_id;
            out->image = makeBrightU8(bright_px);
            out->image.camera_id = id_;
            out->device_timestamp = 0;
            return oi::Status::Ok();
        }

        // 脚本已播完且不自动重复：真的睡满 timeout_ms 返回超时。
        if (timeout_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms));
        }
        return {oi::StatusCode::kDeadlineExceeded, "script exhausted"};
    }

private:
    std::string id_;
    std::shared_ptr<FakeCameraScript> script_;
    int open_idx_ = 0;
    bool started_ = false;
};

class FakeCameraDriver final : public oi::ICameraDriver {
public:
    FakeCameraDriver() { FakeCameraBroker::instance().onDriverCreated(); }

    oi::CameraDriverInfo info() const override {
        oi::CameraDriverInfo info;
        info.name = "acquire.fake_live";
        info.version = "0.1.0";
        info.license = "Apache-2.0";
        info.summary = "Scripted fake camera driver for live_runner tests";
        return info;
    }

    bool available() const override { return true; }

    oi::Status enumerate(std::vector<oi::CameraDeviceInfo>* out) override {
        if (out != nullptr) out->clear();
        return oi::Status::Ok();
    }

    oi::Status open(const oi::CameraOpenSpec& spec, std::unique_ptr<oi::ICamera>* out) override {
        if (out == nullptr) return {oi::StatusCode::kInvalidArgument, "null out"};
        out->reset();
        auto script = FakeCameraBroker::instance().find(spec.id);
        if (!script) {
            return {oi::StatusCode::kNotFound, "fake camera '" + spec.id + "' not registered"};
        }
        int open_idx = 0;
        {
            std::lock_guard<std::mutex> lock(script->mutex);
            ++script->open_attempts;
            script->open_times.push_back(SteadyClock::now());
            if (script->fail_open_times > 0) {
                --script->fail_open_times;
                return {oi::StatusCode::kNotFound, "camera not powered on yet"};
            }
            open_idx = script->successful_opens++;
        }
        *out = std::make_unique<FakeCamera>(spec.id, std::move(script), open_idx);
        return oi::Status::Ok();
    }
};

std::unique_ptr<oi::ICameraDriver> createFakeCameraDriver() {
    return std::make_unique<FakeCameraDriver>();
}

// 输出布尔而非测量的简单算子，用于端到端覆盖无判定（CycleOutcome::kNone）。
class NoVerdictOp final : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "test.no_verdict";
        i.version = "0.1.0";
        i.license = "Apache-2.0";
        i.summary = "Test operator producing bool without measurements";
        i.inputs = {{"image", "Image"}};
        i.outputs = {{"ok", "bool"}};
        return i;
    }
    oi::Status init(const oi::Params& /*params*/) override { return oi::Status::Ok(); }
    oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                   const std::vector<std::string>& out) override {
        if (ctx.get<oi::Image>(in[0]) == nullptr) {
            return {oi::StatusCode::kNotFound, "missing image"};
        }
        ctx.set(out[0], true);
        return oi::Status::Ok();
    }
};

std::unique_ptr<oi::IOperator> createNoVerdictOp() { return std::make_unique<NoVerdictOp>(); }

oi::StationConfig makeStation(const std::string& id, const std::string& flow_path,
                              const std::string& camera_id, int grab_timeout_ms = 200,
                              int reconnect_interval_ms = 100) {
    oi::StationConfig cfg;
    cfg.id = id;
    cfg.flow_path = flow_path;
    cfg.grab_timeout_ms = grab_timeout_ms;
    cfg.reconnect_interval_ms = reconnect_interval_ms;
    oi::StationCamera cam;
    cam.input = "image";
    cam.driver = "acquire.fake_live";
    cam.open.id = camera_id;
    cfg.cameras.push_back(std::move(cam));
    return cfg;
}

// ---------------------------------------------------------------------------
// 各场景测试用例
// ---------------------------------------------------------------------------

void testOverallVerdict() {
    oi::Context ctx;
    CHECK(oi::cli::overallVerdict(ctx, {}) == oi::Verdict::kUnknown);
    CHECK(oi::cli::overallVerdict(ctx, {"missing.key"}) == oi::Verdict::kUnknown);

    ctx.set("a.flag", true);
    CHECK(oi::cli::overallVerdict(ctx, {"a.flag"}) == oi::Verdict::kUnknown);

    oi::Measurement m_unk;
    m_unk.verdict = oi::Verdict::kUnknown;
    oi::Measurement m_pass;
    m_pass.verdict = oi::Verdict::kPass;
    oi::Measurement m_fail;
    m_fail.verdict = oi::Verdict::kFail;

    ctx.set("n1.m", std::vector<oi::Measurement>{m_unk});
    CHECK(oi::cli::overallVerdict(ctx, {"n1.m"}) == oi::Verdict::kUnknown);

    ctx.set("n2.m", std::vector<oi::Measurement>{m_unk, m_pass});
    CHECK(oi::cli::overallVerdict(ctx, {"n1.m", "n2.m"}) == oi::Verdict::kPass);

    ctx.set("n3.m", std::vector<oi::Measurement>{m_pass, m_fail});
    CHECK(oi::cli::overallVerdict(ctx, {"n1.m", "n2.m", "n3.m"}) == oi::Verdict::kFail);
}

void testStartupErrorsAndCleanup(const oi::Registry& registry) {
    FakeCameraBroker::instance().reset();
    auto cam1 = FakeCameraBroker::instance().addCamera("Cam1");
    auto cam2 = FakeCameraBroker::instance().addCamera("Cam2");

    // 1. 流程文件不存在：错误包含工位 ID
    {
        oi::StationFile sf;
        sf.stations.push_back(makeStation("bad_flow", cliDataPath("no_such_flow.json"), "Cam1"));
        oi::cli::LiveRunner runner;
        const oi::Status st = runner.init(sf, registry);
        CHECK(!st.ok());
        CHECK(st.message().find("bad_flow") != std::string::npos);
    }

    // 2. 相机 input 与流程输入名不匹配
    {
        oi::StationFile sf;
        auto cfg = makeStation("bad_input", cliDataPath("count_bright.json"), "Cam1");
        cfg.cameras[0].input = "other_image";
        sf.stations.push_back(std::move(cfg));
        oi::cli::LiveRunner runner;
        const oi::Status st = runner.init(sf, registry);
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
        CHECK(st.message().find("bad_input") != std::string::npos);
    }

    // 3. 未知驱动名
    {
        oi::StationFile sf;
        auto cfg = makeStation("bad_drv", cliDataPath("count_bright.json"), "Cam1");
        cfg.cameras[0].driver = "acquire.does_not_exist";
        sf.stations.push_back(std::move(cfg));
        oi::cli::LiveRunner runner;
        const oi::Status st = runner.init(sf, registry);
        CHECK(!st.ok());
        CHECK(st.message().find("bad_drv") != std::string::npos);
    }

    // 4. 工位 1 打开相机成功，工位 2 的 setFeature() 失败 -> 返回带工位 ID、参数名和值的错误，
    //    并且工位 1 已经打开的相机必须被关闭（currently_open == 0）。
    {
        cam2->fail_feature_on_open_index = 0;
        cam2->fail_feature_name = "ExposureTime";

        oi::StationFile sf;
        sf.stations.push_back(makeStation("st_ok", cliDataPath("count_bright.json"), "Cam1"));
        auto cfg2 = makeStation("st_bad_feat", cliDataPath("count_bright.json"), "Cam2");
        cfg2.cameras[0].features.push_back({"ExposureTime", "999999"});
        sf.stations.push_back(std::move(cfg2));

        oi::cli::LiveRunner runner;
        const oi::Status st = runner.init(sf, registry);
        CHECK(!st.ok());
        CHECK(st.message().find("st_bad_feat") != std::string::npos);
        CHECK(st.message().find("ExposureTime") != std::string::npos);
        CHECK(st.message().find("999999") != std::string::npos);
        {
            std::lock_guard<std::mutex> lock(cam1->mutex);
            CHECK(cam1->successful_opens == 1);
            CHECK(cam1->currently_open == 0);
        }
        {
            std::lock_guard<std::mutex> lock(cam2->mutex);
            CHECK(cam2->currently_open == 0);
        }
    }
}

// 注入过去的图像时间戳，用运行前和回调时的时刻夹住实际耗时，不依赖固定的调度速度。
void testImageLatency(const oi::Registry& registry) {
    FakeCameraBroker::instance().reset();
    auto cam = FakeCameraBroker::instance().addCamera("Timing");
    const auto timestamp = steadyNowNs() - 100'000'000;
    cam->script.push_back({GrabAction::Kind::kFrame, 1, makeBrightU8(6, timestamp), false});
    auto unstamped = makeBrightU8(6);
    unstamped.timestamp_ns = 0;
    cam->script.push_back({GrabAction::Kind::kFrame, 2, unstamped, false});

    oi::StationFile sf;
    sf.stations.push_back(makeStation("timing", cliDataPath("count_bright.json"), "Timing"));
    oi::cli::LiveRunner runner;
    oi::cli::LiveCallbacks cb;
    const auto before = steadyNowNs();
    int seen = 0;
    cb.on_cycle = [&](const oi::cli::CycleResult& r) {
        CHECK(r.outcome == oi::cli::CycleOutcome::kPass);
        if (++seen == 1) {
            CHECK(r.latency_ms >= static_cast<double>(before - timestamp) / 1e6);
            CHECK(r.latency_ms <= static_cast<double>(steadyNowNs() - timestamp) / 1e6);
        } else {
            CHECK(r.latency_ms == r.flow_ms);
        }
    };
    const bool started = runner.init(sf, registry, std::move(cb), {2}).ok() && runner.start().ok();
    CHECK(started);
    if (!started) return;
    CHECK(waitUntil([&] { return runner.allFinished(); }));
    runner.requestStop();
    runner.wait();
    CHECK(seen == 2);
}

void testNormalCyclesVerdictsAndStats(const oi::Registry& registry) {
    FakeCameraBroker::instance().reset();
    auto cam_pass = FakeCameraBroker::instance().addCamera("CamPass");
    auto cam_fail = FakeCameraBroker::instance().addCamera("CamFail");
    auto cam_none = FakeCameraBroker::instance().addCamera("CamNone");

    // 准备一个零拷贝指针校验用的图像。
    oi::Image shared_img = makeBrightU8(6);
    const std::uint8_t* expected_ptr = shared_img.data.get();
    for (std::uint64_t f = 1; f <= 4; ++f) {
        cam_pass->script.push_back({GrabAction::Kind::kFrame, f, shared_img, true});
        cam_fail->script.push_back({GrabAction::Kind::kFrame, f, makeBrightU8(6), true});
        cam_none->script.push_back({GrabAction::Kind::kFrame, f, makeBrightU8(6), true});
    }

    // 临时写一个无判定流程 JSON（文件名带随机数，避免并发运行多个测试进程互相踩踏）。
    std::random_device rd;
    const std::uint64_t nonce = (static_cast<std::uint64_t>(rd()) << 32) ^
                                static_cast<std::uint64_t>(rd()) ^
                                static_cast<std::uint64_t>(steadyNowNs());
    const std::filesystem::path tmp_flow =
        std::filesystem::temp_directory_path() /
        ("oi_live_runner_test_no_verdict_" + std::to_string(nonce) + ".json");
    {
        std::ofstream ofs(tmp_flow);
        ofs << R"({
  "format": "openinspect.flow",
  "version": 1,
  "inputs": [{"name": "image", "type": "Image"}],
  "nodes": [
    {"id": "n", "op": "test.no_verdict", "inputs": {"image": "input.image"}}
  ],
  "outputs": ["n.ok"]
})";
    }
    struct TmpRemover {
        std::filesystem::path path;
        ~TmpRemover() {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } remover{tmp_flow};

    oi::StationFile sf;
    sf.stations.push_back(makeStation("pass_st", cliDataPath("count_bright.json"), "CamPass"));
    sf.stations.push_back(
        makeStation("fail_st", cliDataPath("count_bright_strict.json"), "CamFail"));
    sf.stations.push_back(makeStation("none_st", tmp_flow.u8string(), "CamNone"));

    std::mutex res_mu;
    std::vector<oi::cli::CycleResult> results;
    oi::cli::LiveCallbacks cbs;
    cbs.on_cycle = [&](const oi::cli::CycleResult& r) {
        std::lock_guard<std::mutex> lock(res_mu);
        results.push_back(r);
    };

    oi::cli::LiveRunner runner;
    const bool init_ok = runner.init(sf, registry, std::move(cbs), {4}).ok();
    CHECK(init_ok);
    if (!init_ok) return;
    CHECK(FakeCameraBroker::instance().driverInstances() == 3);
    const bool start_ok = runner.start().ok();
    CHECK(start_ok);
    if (!start_ok) return;
    CHECK(waitUntil([&]() { return runner.allFinished(); }, 5000));
    runner.wait();

    const auto interval = runner.takeIntervalStats();
    const auto total = runner.totalStats();
    CHECK(total.size() == 3);
    CHECK(interval.size() == 3);
    if (total.size() != 3 || interval.size() != 3) return;

    CHECK(total[0].station_id == "pass_st" && total[0].cycles == 4 && total[0].pass_count == 4 &&
          total[0].fail_count == 0 && total[0].none_count == 0 && total[0].error_count == 0 &&
          total[0].dropped_frames == 0 && total[0].reconnect_count == 0 &&
          total[0].timing_count == 4);
    CHECK(total[0].flow_ms.max >= 0.0 && total[0].latency_ms.max >= 0.0);
    CHECK(total[0].rate_per_sec > 0.0);
    CHECK(interval[0].cycles == 4 && interval[0].pass_count == 4);

    // 再次 takeIntervalStats() 区间应已清零，而 totalStats() 保持不变。
    const auto interval2 = runner.takeIntervalStats();
    const auto total2 = runner.totalStats();
    CHECK(interval2.size() == 3);
    CHECK(total2.size() == 3);
    if (interval2.size() == 3 && total2.size() == 3) {
        CHECK(interval2[0].cycles == 0);
        CHECK(total2[0].cycles == 4);
    }

    CHECK(total[1].station_id == "fail_st" && total[1].cycles == 4 && total[1].fail_count == 4 &&
          total[1].pass_count == 0);
    CHECK(total[2].station_id == "none_st" && total[2].cycles == 4 && total[2].none_count == 4 &&
          total[2].pass_count == 0 && total[2].fail_count == 0);

    // 校验回调里的 Image 共享同一像素缓冲区（无拷贝）。
    {
        std::lock_guard<std::mutex> lock(res_mu);
        CHECK(results.size() == 12);
        int pass_seen = 0;
        for (const auto& r : results) {
            if (r.station_id == "pass_st") {
                ++pass_seen;
                CHECK(r.outcome == oi::cli::CycleOutcome::kPass);
                CHECK(r.image.data.get() == expected_ptr);
            }
        }
        CHECK(pass_seen == 4);
    }
}

// collect_outputs：CycleResult::outputs 按流程的 outputs 带上输出；不要时为空（oi_cli live
// 的默认）。
void testCollectOutputs(const oi::Registry& registry) {
    for (const bool collect : {true, false}) {
        FakeCameraBroker::instance().reset();
        auto cam = FakeCameraBroker::instance().addCamera("CamOut");
        cam->script.push_back({GrabAction::Kind::kFrame, 1, makeBrightU8(3), true});
        cam->script.push_back({GrabAction::Kind::kFrame, 2, makeBrightU8(30), true});
        cam->script.push_back({GrabAction::Kind::kFrame, 3, makeU16Image(), true});  // 流程出错

        oi::StationFile sf;
        sf.stations.push_back(makeStation("out_st", cliDataPath("count_bright.json"), "CamOut"));
        std::mutex res_mu;
        std::vector<oi::cli::CycleResult> results;
        oi::cli::LiveCallbacks cbs;
        cbs.on_cycle = [&](const oi::cli::CycleResult& r) {
            std::lock_guard<std::mutex> lock(res_mu);
            results.push_back(r);
        };
        oi::cli::LiveRunOptions options;
        options.max_cycles = 3;
        options.collect_outputs = collect;
        oi::cli::LiveRunner runner;
        const bool ok =
            runner.init(sf, registry, std::move(cbs), options).ok() && runner.start().ok();
        CHECK(ok);
        if (!ok) continue;
        CHECK(waitUntil([&]() { return runner.allFinished(); }, 5000));
        runner.wait();

        std::lock_guard<std::mutex> lock(res_mu);
        CHECK(results.size() == 3);
        if (results.size() != 3) continue;
        if (!collect) {
            for (const auto& r : results) CHECK(r.outputs.empty());
            continue;
        }
        for (int i = 0; i < 2; ++i) {
            const auto& r = results[static_cast<std::size_t>(i)];
            CHECK(r.outputs.size() == 1);
            if (r.outputs.size() != 1) continue;
            CHECK(r.outputs[0].first == "count.measurements");
            const auto* m = std::get_if<std::vector<oi::Measurement>>(&r.outputs[0].second);
            CHECK(m != nullptr && !m->empty());
            if (m != nullptr && !m->empty()) {
                CHECK(m->front().value == (i == 0 ? 3.0 : 30.0));
                CHECK(m->front().verdict == (i == 0 ? oi::Verdict::kPass : oi::Verdict::kFail));
            }
        }
        // 流程出错时没有输出。
        CHECK(results[2].outcome == oi::cli::CycleOutcome::kError && results[2].outputs.empty());
    }
}

void testTimeoutAndDroppedFrames(const oi::Registry& registry) {
    FakeCameraBroker::instance().reset();
    auto cam = FakeCameraBroker::instance().addCamera("CamDrop");

    // 超时 -> 帧 65532 -> 超时 -> 帧 65535（丢 2 帧）-> 帧 1（16 位回绕，丢 0 帧）-> 帧 4（丢 2
    // 帧） 合计 4 件检测、4 帧丢帧、0 错误、0 重连。
    cam->script.push_back({GrabAction::Kind::kTimeout, 0, {}, true});
    cam->script.push_back({GrabAction::Kind::kFrame, 65532, makeBrightU8(6), true});
    cam->script.push_back({GrabAction::Kind::kTimeout, 0, {}, true});
    cam->script.push_back({GrabAction::Kind::kFrame, 65535, makeBrightU8(6), true});
    cam->script.push_back({GrabAction::Kind::kFrame, 1, makeBrightU8(6), true});
    cam->script.push_back({GrabAction::Kind::kFrame, 4, makeBrightU8(6), true});

    oi::StationFile sf;
    sf.stations.push_back(makeStation("drop_st", cliDataPath("count_bright.json"), "CamDrop",
                                      /*grab_timeout_ms=*/30, /*reconnect_interval_ms=*/100));

    oi::cli::LiveRunner runner;
    if (!runner.init(sf, registry, {}, {4}).ok()) {
        CHECK(false);
        return;
    }
    if (!runner.start().ok()) {
        CHECK(false);
        return;
    }
    CHECK(waitUntil([&]() { return runner.allFinished(); }, 5000));
    runner.wait();

    const auto total = runner.totalStats();
    CHECK(total.size() == 1);
    if (total.size() != 1) return;
    CHECK(total[0].cycles == 4);
    CHECK(total[0].pass_count == 4);
    CHECK(total[0].error_count == 0);
    CHECK(total[0].reconnect_count == 0);
    CHECK(total[0].dropped_frames == 4);
}

void testDisconnectReconnectAndFeatureReapply(const oi::Registry& registry) {
    FakeCameraBroker::instance().reset();
    auto cam = FakeCameraBroker::instance().addCamera("CamReconn");

    // open #0：出 1 帧（frame_id=50），随后断线（kUnavailable）；
    // open #1：重连时第 2 个参数 Gain 设置失败 -> 记 camera_error_count、关相机等下次；
    // open #2：重连成功，按顺序重设参数，帧号归零重置为 1、2（跨断线不应误算丢帧）。
    cam->fail_feature_on_open_index = 1;
    cam->fail_feature_name = "Gain";
    cam->script.push_back({GrabAction::Kind::kFrame, 50, makeBrightU8(6), true});
    cam->script.push_back({GrabAction::Kind::kUnavailable, 0, {}, true});
    cam->script.push_back({GrabAction::Kind::kFrame, 1, makeBrightU8(6), true});
    cam->script.push_back({GrabAction::Kind::kFrame, 2, makeBrightU8(6), true});

    oi::StationFile sf;
    auto cfg = makeStation("reconn_st", cliDataPath("count_bright.json"), "CamReconn",
                           /*grab_timeout_ms=*/100, /*reconnect_interval_ms=*/120);
    cfg.cameras[0].features = {{"ExposureTime", "5000"}, {"Gain", "2"}};
    sf.stations.push_back(std::move(cfg));

    std::mutex ev_mu;
    std::vector<oi::cli::CameraEvent> events;
    oi::cli::LiveCallbacks cbs;
    cbs.on_camera_event = [&](const oi::cli::CameraEvent& ev) {
        std::lock_guard<std::mutex> lock(ev_mu);
        events.push_back(ev);
    };

    oi::cli::LiveRunner runner;
    const bool init_ok = runner.init(sf, registry, std::move(cbs), {3}).ok();
    CHECK(init_ok);
    if (!init_ok) return;
    const bool start_ok = runner.start().ok();
    CHECK(start_ok);
    if (!start_ok) return;
    CHECK(waitUntil([&]() { return runner.allFinished(); }, 5000));
    runner.wait();

    const auto total = runner.totalStats();
    CHECK(total.size() == 1);
    if (total.size() == 1) {
        CHECK(total[0].cycles == 3);
        CHECK(total[0].pass_count == 3);
        CHECK(total[0].dropped_frames == 0);
        CHECK(total[0].reconnect_count == 1);
        CHECK(total[0].camera_error_count == 1);
    }

    {
        std::lock_guard<std::mutex> lock(cam->mutex);
        CHECK(cam->successful_opens == 3);
        CHECK(cam->currently_open == 0);
        CHECK(cam->stop_calls >= 2);
        CHECK(cam->feature_calls_per_open.size() == 3);
        const std::vector<std::pair<std::string, std::string>> want_feats = {
            {"ExposureTime", "5000"}, {"Gain", "2"}};
        if (cam->feature_calls_per_open.size() == 3) {
            CHECK(cam->feature_calls_per_open[0] == want_feats);
            CHECK(cam->feature_calls_per_open[1] == want_feats);
            CHECK(cam->feature_calls_per_open[2] == want_feats);
        }
        // 两次重连间隔均应接近 reconnect_interval_ms（120 ms），留足 CI 余量查 >= 80 ms。
        CHECK(cam->open_times.size() == 3);
        if (cam->open_times.size() == 3) {
            const auto gap_1_2_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        cam->open_times[2] - cam->open_times[1])
                                        .count();
            CHECK(gap_1_2_ms >= 80);
        }
    }

    {
        std::lock_guard<std::mutex> lock(ev_mu);
        CHECK(events.size() == 4);
        if (events.size() == 4) {
            CHECK(events[0].kind == oi::cli::CameraEventKind::kConnected &&
                  !events[0].is_reconnect);
            CHECK(events[1].kind == oi::cli::CameraEventKind::kDisconnected);
            CHECK(events[2].kind == oi::cli::CameraEventKind::kReconnectError);
            CHECK(events[3].kind == oi::cli::CameraEventKind::kConnected && events[3].is_reconnect);
        }
    }
}

void testStartupOpenFailThenConnect(const oi::Registry& registry) {
    FakeCameraBroker::instance().reset();
    auto cam = FakeCameraBroker::instance().addCamera("CamLate");
    cam->fail_open_times = 2;  // init() 第 1 次失败，工位线程第 2 次仍失败，第 3 次成功
    cam->script.push_back({GrabAction::Kind::kFrame, 1, makeBrightU8(6), true});
    cam->script.push_back({GrabAction::Kind::kFrame, 2, makeBrightU8(6), true});

    oi::StationFile sf;
    auto cfg = makeStation("late_st", cliDataPath("count_bright.json"), "CamLate",
                           /*grab_timeout_ms=*/100, /*reconnect_interval_ms=*/80);
    cfg.cameras[0].features = {{"PixelFormat", "Mono8"}};
    sf.stations.push_back(std::move(cfg));

    std::mutex ev_mu;
    std::vector<oi::cli::CameraEvent> events;
    oi::cli::LiveCallbacks cbs;
    cbs.on_camera_event = [&](const oi::cli::CameraEvent& ev) {
        std::lock_guard<std::mutex> lock(ev_mu);
        events.push_back(ev);
    };

    oi::cli::LiveRunner runner;
    // 启动时 open() 失败不应报错退出。
    const bool init_ok = runner.init(sf, registry, std::move(cbs), {2}).ok();
    CHECK(init_ok);
    if (!init_ok) return;
    {
        std::lock_guard<std::mutex> lock(ev_mu);
        CHECK(events.size() == 1 && events[0].kind == oi::cli::CameraEventKind::kWaiting);
    }

    const bool start_ok = runner.start().ok();
    CHECK(start_ok);
    if (!start_ok) return;
    CHECK(waitUntil([&]() { return runner.allFinished(); }, 5000));
    runner.wait();

    const auto total = runner.totalStats();
    CHECK(total.size() == 1);
    if (total.size() == 1) {
        CHECK(total[0].cycles == 2);
        CHECK(total[0].pass_count == 2);
        // 启动时第一次连上不算重连。
        CHECK(total[0].reconnect_count == 0);
    }
    {
        std::lock_guard<std::mutex> lock(cam->mutex);
        CHECK(cam->open_attempts == 3);
        CHECK(cam->successful_opens == 1);
        CHECK(cam->feature_calls_per_open.size() == 1);
        if (cam->feature_calls_per_open.size() == 1) {
            CHECK(cam->feature_calls_per_open[0].size() == 1 &&
                  cam->feature_calls_per_open[0][0].first == "PixelFormat");
        }
    }
    {
        std::lock_guard<std::mutex> lock(ev_mu);
        CHECK(events.size() == 2);
        if (events.size() == 2) {
            CHECK(events[1].kind == oi::cli::CameraEventKind::kConnected &&
                  !events[1].is_reconnect);
        }
    }
}

void testSoftwareTriggerIntervalAndNoCatchup(const oi::Registry& registry) {
    // 子测试 1：按间隔触发 3 次（不落后），不发多余的第 4 次触发。
    {
        FakeCameraBroker::instance().reset();
        auto cam = FakeCameraBroker::instance().addCamera("CamSw1");
        cam->require_software_trigger = true;
        cam->repeat_last_frame_forever = true;

        oi::StationFile sf;
        auto cfg = makeStation("sw1", cliDataPath("count_bright.json"), "CamSw1",
                               /*grab_timeout_ms=*/500, /*reconnect_interval_ms=*/100);
        cfg.cameras[0].software_trigger_interval_ms = 120;
        sf.stations.push_back(std::move(cfg));

        oi::cli::LiveRunner runner;
        const bool init_ok = runner.init(sf, registry, {}, {3}).ok();
        CHECK(init_ok);
        if (init_ok) {
            const bool start_ok = runner.start().ok();
            CHECK(start_ok);
            if (start_ok) {
                CHECK(waitUntil([&]() { return runner.allFinished(); }, 5000));
                runner.wait();

                const auto total = runner.totalStats();
                CHECK(total.size() == 1);
                if (total.size() == 1) CHECK(total[0].cycles == 3);
            }
        }
        std::lock_guard<std::mutex> lock(cam->mutex);
        CHECK(cam->trigger_times.size() == 3);
        if (cam->trigger_times.size() == 3) {
            const auto d01 = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 cam->trigger_times[1] - cam->trigger_times[0])
                                 .count();
            const auto d12 = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 cam->trigger_times[2] - cam->trigger_times[1])
                                 .count();
            CHECK(d01 >= 90);
            CHECK(d12 >= 90);
        }
    }

    // 子测试 2：处理耗时远超触发间隔（落后）时不补发，下次触发定在“现在 + 间隔”。
    {
        FakeCameraBroker::instance().reset();
        auto cam = FakeCameraBroker::instance().addCamera("CamSw2");
        cam->require_software_trigger = true;
        cam->repeat_last_frame_forever = true;

        oi::StationFile sf;
        auto cfg = makeStation("sw2", cliDataPath("count_bright.json"), "CamSw2",
                               /*grab_timeout_ms=*/500, /*reconnect_interval_ms=*/100);
        cfg.cameras[0].software_trigger_interval_ms = 90;
        sf.stations.push_back(std::move(cfg));

        oi::cli::LiveCallbacks cbs;
        cbs.on_cycle = [](const oi::cli::CycleResult& r) {
            // 第 1 件故意慢 250 ms（远超 90 ms 间隔），若错误按原时刻补发，第 2、3 次触发间隔会接近
            // 0 ms。
            if (r.seq == 1) {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
        };

        oi::cli::LiveRunner runner;
        const bool init_ok = runner.init(sf, registry, std::move(cbs), {3}).ok();
        CHECK(init_ok);
        if (init_ok) {
            const bool start_ok = runner.start().ok();
            CHECK(start_ok);
            if (start_ok) {
                CHECK(waitUntil([&]() { return runner.allFinished(); }, 5000));
                runner.wait();

                const auto total = runner.totalStats();
                CHECK(total.size() == 1);
                if (total.size() == 1) CHECK(total[0].cycles == 3);
            }
        }
        std::lock_guard<std::mutex> lock(cam->mutex);
        CHECK(cam->trigger_times.size() == 3);
        if (cam->trigger_times.size() == 3) {
            const auto d01 = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 cam->trigger_times[1] - cam->trigger_times[0])
                                 .count();
            const auto d12 = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 cam->trigger_times[2] - cam->trigger_times[1])
                                 .count();
            CHECK(d01 >= 220);
            // 关键断言：第 2 次触发之后重定在“现在 + 90 ms”，第 3 次不会立刻补发。
            CHECK(d12 >= 60);
        }
    }
}

void testStopResponsiveness(const oi::Registry& registry) {
    // 1. 正在 grab() 等待超时期间收到停止请求：应在 grab_timeout_ms 加余量内退出并调用 stop()。
    {
        FakeCameraBroker::instance().reset();
        auto cam = FakeCameraBroker::instance().addCamera("CamIdle");

        oi::StationFile sf;
        sf.stations.push_back(makeStation("idle_st", cliDataPath("count_bright.json"), "CamIdle",
                                          /*grab_timeout_ms=*/120, /*reconnect_interval_ms=*/2000));

        oi::cli::LiveRunner runner;
        CHECK(runner.init(sf, registry).ok());
        CHECK(runner.start().ok());
        CHECK(waitUntil(
            [&]() {
                std::lock_guard<std::mutex> lock(cam->mutex);
                return cam->grab_calls >= 1;
            },
            2000));

        const auto t0 = SteadyClock::now();
        runner.requestStop();
        runner.wait();
        const auto stop_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - t0).count();
        CHECK(stop_ms < 600);

        std::lock_guard<std::mutex> lock(cam->mutex);
        CHECK(cam->stop_calls >= 1);
        CHECK(cam->currently_open == 0);
    }

    // 2. 处于很长的 reconnect_interval_ms（5000 ms）睡眠期间收到停止请求：分段睡应立刻退出。
    {
        FakeCameraBroker::instance().reset();
        auto cam = FakeCameraBroker::instance().addCamera("CamLongReconn");
        cam->fail_open_times = 100;

        oi::StationFile sf;
        sf.stations.push_back(makeStation("reconn_stop_st", cliDataPath("count_bright.json"),
                                          "CamLongReconn", /*grab_timeout_ms=*/100,
                                          /*reconnect_interval_ms=*/5000));

        oi::cli::LiveRunner runner;
        CHECK(runner.init(sf, registry).ok());
        CHECK(runner.start().ok());
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        const auto t0 = SteadyClock::now();
        runner.requestStop();
        runner.wait();
        const auto stop_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - t0).count();
        CHECK(stop_ms < 500);
    }

    // 3. init() 和 start() 之间收到停止请求：start() 不能吞掉它，工位线程应立刻退出且不启动采集。
    {
        FakeCameraBroker::instance().reset();
        auto cam = FakeCameraBroker::instance().addCamera("CamPreStop");
        cam->repeat_last_frame_forever = true;

        oi::StationFile sf;
        sf.stations.push_back(makeStation("prestop_st", cliDataPath("count_bright.json"),
                                          "CamPreStop", /*grab_timeout_ms=*/200,
                                          /*reconnect_interval_ms=*/200));

        oi::cli::LiveRunner runner;
        const bool init_ok = runner.init(sf, registry).ok();
        CHECK(init_ok);
        if (!init_ok) return;
        runner.requestStop();
        const bool start_ok = runner.start().ok();
        CHECK(start_ok);
        if (!start_ok) return;
        runner.wait();

        CHECK(runner.allFinished());
        const auto total = runner.totalStats();
        CHECK(total.size() == 1);
        if (total.size() == 1) CHECK(total[0].cycles == 0);
        std::lock_guard<std::mutex> lock(cam->mutex);
        CHECK(cam->start_calls == 0);
        CHECK(cam->currently_open == 0);
    }
}

void testFlowErrorContinuesRunning(const oi::Registry& registry) {
    FakeCameraBroker::instance().reset();
    auto cam = FakeCameraBroker::instance().addCamera("CamErr");
    cam->script.push_back({GrabAction::Kind::kFrame, 1, makeBrightU8(6), true});
    // U16 图像传给只接受单通道 U8 的 example.threshold_count，会返回 kInvalidArgument。
    cam->script.push_back({GrabAction::Kind::kFrame, 2, makeU16Image(), true});
    cam->script.push_back({GrabAction::Kind::kFrame, 3, makeBrightU8(6), true});

    oi::StationFile sf;
    sf.stations.push_back(makeStation("err_st", cliDataPath("count_bright.json"), "CamErr"));

    std::mutex mu;
    std::vector<oi::cli::CycleResult> results;
    oi::cli::LiveCallbacks cbs;
    cbs.on_cycle = [&](const oi::cli::CycleResult& r) {
        std::lock_guard<std::mutex> lock(mu);
        results.push_back(r);
    };

    oi::cli::LiveRunner runner;
    const bool init_ok = runner.init(sf, registry, std::move(cbs), {3}).ok();
    CHECK(init_ok);
    if (!init_ok) return;
    const bool start_ok = runner.start().ok();
    CHECK(start_ok);
    if (!start_ok) return;
    CHECK(waitUntil([&]() { return runner.allFinished(); }, 5000));
    runner.wait();

    const auto total = runner.totalStats();
    CHECK(total.size() == 1);
    if (total.size() == 1) {
        CHECK(total[0].cycles == 3);
        CHECK(total[0].pass_count == 2);
        CHECK(total[0].error_count == 1);
        CHECK(total[0].timing_count == 2);
    }

    std::lock_guard<std::mutex> lock(mu);
    CHECK(results.size() == 3);
    if (results.size() == 3) {
        CHECK(results[0].outcome == oi::cli::CycleOutcome::kPass &&
              results[0].error_code == oi::StatusCode::kOk);
        CHECK(results[1].outcome == oi::cli::CycleOutcome::kError &&
              results[1].error_code == oi::StatusCode::kInvalidArgument &&
              !results[1].error_message.empty());
        CHECK(results[2].outcome == oi::cli::CycleOutcome::kPass);
    }
}

void testPerStationElapsedTimeAndRate(const oi::Registry& registry) {
    FakeCameraBroker::instance().reset();
    auto cam_fast = FakeCameraBroker::instance().addCamera("CamFast");
    auto cam_slow = FakeCameraBroker::instance().addCamera("CamSlow");

    // fast 连续立刻出 3 帧；slow 每帧前先超时 120 ms 再出帧（总耗时约 >= 360 ms）。
    for (std::uint64_t f = 1; f <= 3; ++f) {
        cam_fast->script.push_back({GrabAction::Kind::kFrame, f, makeBrightU8(6), true});
        cam_slow->script.push_back({GrabAction::Kind::kTimeout, 0, {}, true});
        cam_slow->script.push_back({GrabAction::Kind::kFrame, f, makeBrightU8(6), true});
    }

    oi::StationFile sf;
    sf.stations.push_back(makeStation("fast", cliDataPath("count_bright.json"), "CamFast",
                                      /*grab_timeout_ms=*/120, /*reconnect_interval_ms=*/100));
    sf.stations.push_back(makeStation("slow", cliDataPath("count_bright.json"), "CamSlow",
                                      /*grab_timeout_ms=*/120, /*reconnect_interval_ms=*/100));

    oi::cli::LiveRunner runner;
    const bool init_ok = runner.init(sf, registry, {}, {3}).ok();
    CHECK(init_ok);
    if (!init_ok) return;
    const bool start_ok = runner.start().ok();
    CHECK(start_ok);
    if (!start_ok) return;
    CHECK(waitUntil([&]() { return runner.allFinished(); }, 5000));
    runner.wait();

    const auto total = runner.totalStats();
    CHECK(total.size() == 2);
    if (total.size() != 2) return;
    CHECK(total[0].cycles == 3 && total[1].cycles == 3);
    CHECK(total[1].elapsed_sec >= 0.25);
    // 先跑完的 fast 工位按自己的结束时刻计算 elapsed_sec，应明显小于 slow，且速率明显更高。
    CHECK(total[0].elapsed_sec < total[1].elapsed_sec * 0.5);
    CHECK(total[0].rate_per_sec > total[1].rate_per_sec * 2.0);

    // 区间统计同样按各工位各自的结束时刻计算，且再次取区间时已结束工位耗时为 0。
    const auto iv1 = runner.takeIntervalStats();
    CHECK(iv1.size() == 2);
    if (iv1.size() == 2) {
        CHECK(iv1[0].cycles == 3 && iv1[1].cycles == 3);
        CHECK(iv1[0].elapsed_sec < iv1[1].elapsed_sec * 0.5);
        CHECK(iv1[0].rate_per_sec > iv1[1].rate_per_sec * 2.0);
    }
    const auto iv2 = runner.takeIntervalStats();
    CHECK(iv2.size() == 2);
    if (iv2.size() == 2) {
        CHECK(iv2[0].cycles == 0 && iv2[0].elapsed_sec == 0.0);
        CHECK(iv2[1].cycles == 0 && iv2[1].elapsed_sec == 0.0);
    }
}

void testTwoStationsConcurrent(const oi::Registry& registry) {
    FakeCameraBroker::instance().reset();
    auto cam_top = FakeCameraBroker::instance().addCamera("CamTop");
    auto cam_side = FakeCameraBroker::instance().addCamera("CamSide");
    cam_top->repeat_last_frame_forever = true;
    cam_top->default_bright_pixels = 6;
    cam_side->repeat_last_frame_forever = true;
    cam_side->default_bright_pixels = 6;

    oi::StationFile sf;
    sf.stations.push_back(makeStation("top", cliDataPath("count_bright.json"), "CamTop"));
    sf.stations.push_back(makeStation("side", cliDataPath("count_bright_strict.json"), "CamSide"));

    std::atomic<std::uint64_t> cb_top{0};
    std::atomic<std::uint64_t> cb_side{0};
    oi::cli::LiveCallbacks cbs;
    cbs.on_cycle = [&](const oi::cli::CycleResult& r) {
        if (r.station_id == "top") {
            cb_top.fetch_add(1, std::memory_order_relaxed);
        } else if (r.station_id == "side") {
            cb_side.fetch_add(1, std::memory_order_relaxed);
        }
    };

    constexpr std::uint64_t kCycles = 40;
    oi::cli::LiveRunner runner;
    const bool init_ok = runner.init(sf, registry, std::move(cbs), {kCycles}).ok();
    CHECK(init_ok);
    if (!init_ok) return;
    // 确认每个工位建了各自独立的相机驱动实例。
    CHECK(FakeCameraBroker::instance().driverInstances() == 2);
    const bool start_ok = runner.start().ok();
    CHECK(start_ok);
    if (!start_ok) return;

    // 主线程并发轮询区间与全程统计（TSan 下验证读写同步无竞争）。
    std::uint64_t sum_interval_top = 0;
    std::uint64_t sum_interval_side = 0;
    while (!runner.allFinished()) {
        const auto iv = runner.takeIntervalStats();
        CHECK(iv.size() == 2);
        if (iv.size() == 2) {
            sum_interval_top += iv[0].cycles;
            sum_interval_side += iv[1].cycles;
        }
        (void)runner.totalStats();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    runner.wait();

    const auto tail_iv = runner.takeIntervalStats();
    CHECK(tail_iv.size() == 2);
    if (tail_iv.size() == 2) {
        sum_interval_top += tail_iv[0].cycles;
        sum_interval_side += tail_iv[1].cycles;
    }

    const auto total = runner.totalStats();
    CHECK(total.size() == 2);
    if (total.size() == 2) {
        CHECK(total[0].station_id == "top" && total[0].cycles == kCycles &&
              total[0].pass_count == kCycles);
        CHECK(total[1].station_id == "side" && total[1].cycles == kCycles &&
              total[1].fail_count == kCycles);
    }
    CHECK(sum_interval_top == kCycles);
    CHECK(sum_interval_side == kCycles);
    CHECK(cb_top.load(std::memory_order_relaxed) == kCycles);
    CHECK(cb_side.load(std::memory_order_relaxed) == kCycles);
}

}  // namespace

int main() {
    testOverallVerdict();

    oi::Registry registry;
    oi::PluginLoader loader;
    const oi::Status load_st = loader.load(OI_TEST_PLUGIN_PATH, registry);
    CHECK(load_st.ok());
    if (!load_st.ok()) {
        std::cerr << "Failed to load example_threshold plugin: " << load_st.message() << "\n";
        return 1;
    }
    CHECK(registry.add(&createNoVerdictOp).ok());
    CHECK(registry.addCameraDriver(&createFakeCameraDriver).ok());

    testStartupErrorsAndCleanup(registry);
    testImageLatency(registry);
    testNormalCyclesVerdictsAndStats(registry);
    testCollectOutputs(registry);
    testTimeoutAndDroppedFrames(registry);
    testDisconnectReconnectAndFeatureReapply(registry);
    testStartupOpenFailThenConnect(registry);
    testSoftwareTriggerIntervalAndNoCatchup(registry);
    testStopResponsiveness(registry);
    testFlowErrorContinuesRunning(registry);
    testPerStationElapsedTimeAndRate(registry);
    testTwoStationsConcurrent(registry);

    const int failures = g_failures.load(std::memory_order_relaxed);
    if (failures == 0) {
        std::cout << "all oi_cli live_runner tests passed\n";
    }
    return failures;
}
