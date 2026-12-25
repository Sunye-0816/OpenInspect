// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// LiveRunner::swapFlow / flow / flowText 单元测试（任务 041 第 1 个 PR）。
// 覆盖：
// 1. 连续出图时另一个线程换 1000 次流程：无漏件（seq 连续），每件输出严格等于按 from_seq 算出的值，
//    未改节点零重建零析构，改过的旧节点全部在调用 swapFlow 的线程里析构；
// 2. 正在跑一件（算子阻塞中）时换流程：当前件仍用旧值，swapFlow 等其做完才返回，下一件用新值；
// 3. 等信号拍照工位闲着时换流程：立即返回，下一件用新值；
// 4. 相机未连上正在重连时换流程：立即返回，上线后第一件用新值；
// 5. 还没做过一件时换流程：from_seq 为 1；
// 6. 停下以后、停的过程中换流程：不死锁，1 秒内返回；
// 7. flowText() 加载后等于文件原文、换过后等于新原文；
// 8. 流程文件打不开、加载出错（含中文路径）错误信息与 Flow::fromFile 完全一致；
// 9. swapFlow 错误校验：未 init()、index 越界、next 为空、输入端口不一致。
// 退出码 = 失败的检查数。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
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
#include "oi/flow.h"
#include "oi/operator.h"
#include "oi/registry.h"
#include "oi/station.h"

namespace {

using SteadyClock = std::chrono::steady_clock;
namespace fs = std::filesystem;

std::atomic<int> g_failures{0};

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            g_failures.fetch_add(1, std::memory_order_relaxed);                        \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

bool waitUntil(const std::function<bool()>& pred, int timeout_ms = 5000) {
    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(timeout_ms);
    while (SteadyClock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return pred();
}

oi::Image makeTinyImage() {
    oi::Image img = oi::Image::allocate(4, 4, 1, oi::PixelDepth::kU8);
    std::memset(img.data.get(), 42, img.stride * static_cast<std::size_t>(img.height));
    img.timestamp_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(SteadyClock::now().time_since_epoch())
            .count();
    return img;
}

// ---------------------------------------------------------------------------
// 1. 算子生命周期与阻塞控制（供测试追踪建/放次数、析构线程与单件卡住）
// ---------------------------------------------------------------------------

struct LifecycleLog {
    std::mutex mutex;
    // 注：Flow::fromJson 解析节点时会先构造未 init 的临时对象读 info()，没变的节点再换成旧实例。
    // 这里只统计经过 init() 的真实算子实例。
    int value_created = 0;
    int value_destroyed = 0;
    std::vector<std::thread::id> value_destroy_threads;
    int steady_created = 0;
    int steady_destroyed = 0;
    std::vector<std::thread::id> steady_destroy_threads;
    const void* steady_instance = nullptr;
    bool steady_instance_changed = false;

    void reset() {
        std::lock_guard<std::mutex> lock(mutex);
        value_created = 0;
        value_destroyed = 0;
        value_destroy_threads.clear();
        steady_created = 0;
        steady_destroyed = 0;
        steady_destroy_threads.clear();
        steady_instance = nullptr;
        steady_instance_changed = false;
    }
};

LifecycleLog g_lifecycle;

struct BlockGate {
    std::mutex mutex;
    std::condition_variable cv;
    bool arm = false;
    bool entered = false;
    bool released = false;

    void reset() {
        std::lock_guard<std::mutex> lock(mutex);
        arm = false;
        entered = false;
        released = false;
    }

    void armOnce() {
        std::lock_guard<std::mutex> lock(mutex);
        arm = true;
        entered = false;
        released = false;
    }

    void maybeBlock() {
        std::unique_lock<std::mutex> lock(mutex);
        if (!arm) return;
        arm = false;
        entered = true;
        cv.notify_all();
        cv.wait(lock, [this] { return released; });
    }

    bool waitEntered(int timeout_ms = 3000) {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this] { return entered; });
    }

    void release() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            released = true;
        }
        cv.notify_all();
    }
};

BlockGate g_gate;

// 输出参数 value 的小算子，记录自己的初始化/析构次数与析构线程，支持通过 g_gate 在 run() 里卡住。
class ValueOp : public oi::IOperator {
public:
    ~ValueOp() override {
        if (!initialized_) return;
        std::lock_guard<std::mutex> lock(g_lifecycle.mutex);
        ++g_lifecycle.value_destroyed;
        g_lifecycle.value_destroy_threads.push_back(std::this_thread::get_id());
    }

    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "test.swap_value";
        i.version = "0.1.0";
        i.license = "Apache-2.0";
        i.summary = "Outputs its integer value parameter";
        i.inputs = {{"image", "Image", "图像"}};
        i.outputs = {{"out", "std::int64_t", "值"}};
        i.params = {
            {"value", "Output integer value", std::int64_t{0}, -1000000.0, 1000000.0, "值"}};
        return i;
    }

    oi::Status init(const oi::Params& params) override {
        const auto it = params.find("value");
        if (it != params.end()) {
            const auto* v = std::get_if<std::int64_t>(&it->second);
            if (v == nullptr) return {oi::StatusCode::kInvalidArgument, "value must be int"};
            value_ = *v;
        }
        if (!initialized_) {
            initialized_ = true;
            std::lock_guard<std::mutex> lock(g_lifecycle.mutex);
            ++g_lifecycle.value_created;
        }
        return oi::Status::Ok();
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& input_keys,
                   const std::vector<std::string>& output_keys) override {
        if (ctx.get<oi::Image>(input_keys[0]) == nullptr) {
            return {oi::StatusCode::kInvalidArgument, "missing image"};
        }
        g_gate.maybeBlock();
        ctx.set(output_keys[0], value_);
        return oi::Status::Ok();
    }

private:
    bool initialized_ = false;
    std::int64_t value_ = 0;
};

// 不变节点：统计已初始化实例被建了几次、放掉几次、在哪个线程放掉，以及运行期是否始终为同一对象。
class SteadyTrackerOp : public oi::IOperator {
public:
    ~SteadyTrackerOp() override {
        if (!initialized_) return;
        std::lock_guard<std::mutex> lock(g_lifecycle.mutex);
        ++g_lifecycle.steady_destroyed;
        g_lifecycle.steady_destroy_threads.push_back(std::this_thread::get_id());
    }

    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "test.swap_tracker";
        i.version = "0.1.0";
        i.license = "Apache-2.0";
        i.summary = "Tracks construct/destroy count and thread";
        i.inputs = {{"in", "std::int64_t", "输入"}};
        i.outputs = {{"out", "std::int64_t", "输出"}};
        i.params = {{"tag", "Fixed tag", std::int64_t{1}, 0.0, 1000.0, "标记"}};
        return i;
    }

    oi::Status init(const oi::Params&) override {
        if (!initialized_) {
            initialized_ = true;
            std::lock_guard<std::mutex> lock(g_lifecycle.mutex);
            ++g_lifecycle.steady_created;
            if (g_lifecycle.steady_instance == nullptr) {
                g_lifecycle.steady_instance = this;
            }
        }
        return oi::Status::Ok();
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& input_keys,
                   const std::vector<std::string>& output_keys) override {
        const auto* v = ctx.get<std::int64_t>(input_keys[0]);
        if (v == nullptr) return {oi::StatusCode::kInvalidArgument, "missing input"};
        {
            std::lock_guard<std::mutex> lock(g_lifecycle.mutex);
            if (g_lifecycle.steady_instance != this) g_lifecycle.steady_instance_changed = true;
        }
        ctx.set(output_keys[0], *v);
        return oi::Status::Ok();
    }

private:
    bool initialized_ = false;
};

std::unique_ptr<oi::IOperator> createValueOp() { return std::make_unique<ValueOp>(); }
std::unique_ptr<oi::IOperator> createSteadyTrackerOp() {
    return std::make_unique<SteadyTrackerOp>();
}

// ---------------------------------------------------------------------------
// 2. 轻量可控假相机（支持连续高速出图、等信号软件触发、断线/离线重连）
// ---------------------------------------------------------------------------

struct FakeCamControl {
    std::mutex mutex;
    bool online = true;
    bool command_mode = false;
    int pending_triggers = 0;
    int frame_delay_us = 0;  // 连续模式下每帧可选微小延时（0 表示全速出图）
    std::uint64_t next_frame_id = 1;

    void reset() {
        std::lock_guard<std::mutex> lock(mutex);
        online = true;
        command_mode = false;
        pending_triggers = 0;
        frame_delay_us = 0;
        next_frame_id = 1;
    }
};

FakeCamControl g_cam;

class FakeSwapCamera : public oi::ICamera {
public:
    oi::CameraDeviceInfo device() const override {
        oi::CameraDeviceInfo info;
        info.id = "FakeSwap";
        info.model = "FakeSwap";
        return info;
    }

    oi::Status setFeature(const std::string& name, const std::string& value) override {
        if (name == "TriggerMode" && value == "On") {
            std::lock_guard<std::mutex> lock(g_cam.mutex);
            g_cam.command_mode = true;
        }
        return oi::Status::Ok();
    }

    oi::Status getFeature(const std::string&, std::string* out) override {
        *out = "";
        return oi::Status::Ok();
    }

    oi::Status executeCommand(const std::string& name) override {
        if (name == "TriggerSoftware") {
            std::lock_guard<std::mutex> lock(g_cam.mutex);
            if (!g_cam.online) return {oi::StatusCode::kUnavailable, "offline"};
            ++g_cam.pending_triggers;
        }
        return oi::Status::Ok();
    }

    oi::Status start() override {
        std::lock_guard<std::mutex> lock(g_cam.mutex);
        if (!g_cam.online) return {oi::StatusCode::kUnavailable, "offline"};
        return oi::Status::Ok();
    }

    oi::Status stop() override { return oi::Status::Ok(); }

    oi::Status grab(int timeout_ms, oi::Frame* out) override {
        int delay_us = 0;
        bool no_trigger = false;
        {
            std::lock_guard<std::mutex> lock(g_cam.mutex);
            if (!g_cam.online) return {oi::StatusCode::kUnavailable, "offline"};
            if (g_cam.command_mode) {
                if (g_cam.pending_triggers <= 0) {
                    no_trigger = true;
                } else {
                    --g_cam.pending_triggers;
                }
            }
            if (!no_trigger) {
                delay_us = g_cam.frame_delay_us;
                out->frame_id = g_cam.next_frame_id++;
            }
        }
        if (no_trigger) {
            if (timeout_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(std::min(timeout_ms, 5)));
            }
            return {oi::StatusCode::kDeadlineExceeded, "no trigger"};
        }
        if (delay_us > 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(delay_us));
        }
        out->image = makeTinyImage();
        return oi::Status::Ok();
    }
};

class FakeSwapCameraDriver : public oi::ICameraDriver {
public:
    oi::CameraDriverInfo info() const override {
        oi::CameraDriverInfo i;
        i.name = "acquire.fake_swap";
        i.version = "0.1.0";
        i.license = "Apache-2.0";
        return i;
    }

    bool available() const override { return true; }

    oi::Status enumerate(std::vector<oi::CameraDeviceInfo>* out) override {
        out->clear();
        return oi::Status::Ok();
    }

    oi::Status open(const oi::CameraOpenSpec&, std::unique_ptr<oi::ICamera>* out) override {
        std::lock_guard<std::mutex> lock(g_cam.mutex);
        if (!g_cam.online) return {oi::StatusCode::kNotFound, "camera offline"};
        *out = std::make_unique<FakeSwapCamera>();
        return oi::Status::Ok();
    }
};

std::unique_ptr<oi::ICameraDriver> createFakeSwapDriver() {
    return std::make_unique<FakeSwapCameraDriver>();
}

// ---------------------------------------------------------------------------
// 3. 测试辅助函数
// ---------------------------------------------------------------------------

std::string makeFlowJson(std::int64_t val, const std::string& input_name = "image",
                         const std::string& input_type = "Image") {
    return "{\n"
           "  \"format\": \"openinspect.flow\",\n"
           "  \"version\": 1,\n"
           "  \"name\": \"swap_test\",\n"
           "  \"inputs\": [{\"name\": \"" +
           input_name + "\", \"type\": \"" + input_type +
           "\"}],\n"
           "  \"nodes\": [\n"
           "    {\"id\": \"v\", \"op\": \"test.swap_value\", \"params\": {\"value\": " +
           std::to_string(val) + "}, \"inputs\": {\"image\": \"input." + input_name +
           "\"}},\n"
           "    {\"id\": \"keep\", \"op\": \"test.swap_tracker\", \"params\": {\"tag\": 1}, "
           "\"inputs\": {\"in\": \"v.out\"}}\n"
           "  ],\n"
           "  \"outputs\": [\"keep.out\"]\n"
           "}\n";
}

void writeFile(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary);
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

oi::StationFile makeStationFile(const std::string& flow_path,
                                oi::CameraTrigger trigger = oi::CameraTrigger::kCamera,
                                int reconnect_ms = 30) {
    oi::StationFile sf;
    sf.name = "swap_suite";
    oi::StationConfig sc;
    sc.id = "s1";
    sc.flow_path = flow_path;
    sc.grab_timeout_ms = 200;
    sc.reconnect_interval_ms = reconnect_ms;
    oi::StationCamera cam;
    cam.input = "image";
    cam.driver = "acquire.fake_swap";
    cam.open.id = "FakeSwap";
    cam.trigger = trigger;
    sc.cameras.push_back(cam);
    sf.stations.push_back(sc);
    return sf;
}

oi::Registry makeRegistry() {
    oi::Registry reg;
    CHECK(reg.add(&createValueOp).ok());
    CHECK(reg.add(&createSteadyTrackerOp).ok());
    CHECK(reg.addCameraDriver(&createFakeSwapDriver).ok());
    return reg;
}

std::int64_t extractOutValue(const oi::cli::CycleResult& r) {
    for (const auto& kv : r.outputs) {
        if (kv.first == "keep.out") {
            if (const auto* v = std::get_if<std::int64_t>(&kv.second)) return *v;
        }
    }
    return -999999;
}

// ---------------------------------------------------------------------------
// 4. 测试用例
// ---------------------------------------------------------------------------

// 测试 1：连续出图并发换 1000 次 + 没改的节点不重建不放掉 + 旧节点在 swapFlow 线程析构。
void testContinuous1000Swaps(const oi::Registry& reg, const fs::path& root) {
    g_cam.reset();
    g_gate.reset();
    g_lifecycle.reset();

    const fs::path flow_path = root / fs::u8path("连续换流程.json");
    const std::string init_text = makeFlowJson(0);
    writeFile(flow_path, init_text);

    struct Obs {
        std::uint64_t seq;
        std::int64_t value;
    };
    struct SwapRec {
        std::uint64_t from_seq;
        std::int64_t value;
    };

    std::mutex obs_mutex;
    std::vector<Obs> observed;
    std::atomic<std::uint64_t> last_seq{0};

    oi::cli::LiveCallbacks cb;
    cb.on_cycle = [&](const oi::cli::CycleResult& r) {
        CHECK(r.outcome == oi::cli::CycleOutcome::kNone);
        const std::int64_t val = extractOutValue(r);
        {
            std::lock_guard<std::mutex> lock(obs_mutex);
            observed.push_back({r.seq, val});
        }
        last_seq.store(r.seq, std::memory_order_release);
    };

    oi::cli::LiveRunOptions opts;
    opts.collect_outputs = true;

    std::vector<SwapRec> swaps;
    swaps.push_back({1, 0});
    const std::thread::id swapper_tid = std::this_thread::get_id();

    {
        oi::cli::LiveRunner runner;
        CHECK(runner.init(makeStationFile(flow_path.u8string()), reg, cb, opts).ok());
        CHECK(runner.flowText(0) == init_text);
        CHECK(runner.flow(0) != nullptr);

        // init() 建了 1 个 ValueOp（v）和 1 个 SteadyTrackerOp（keep）。
        {
            std::lock_guard<std::mutex> lock(g_lifecycle.mutex);
            CHECK(g_lifecycle.value_created == 1 && g_lifecycle.value_destroyed == 0);
            CHECK(g_lifecycle.steady_created == 1 && g_lifecycle.steady_destroyed == 0);
        }

        CHECK(runner.start().ok());
        CHECK(waitUntil([&] { return last_seq.load(std::memory_order_acquire) >= 1; }));

        constexpr int kSwaps = 1000;
        for (int i = 1; i <= kSwaps; ++i) {
            const std::string next_text = makeFlowJson(i);
            std::unique_ptr<oi::Flow> next_u;
            const auto prev_const = runner.flow(0);
            CHECK(oi::Flow::fromJson(next_text, reg, &next_u, "", prev_const.get()).ok());
            std::shared_ptr<oi::Flow> next_s = std::move(next_u);

            std::uint64_t from_seq = 0;
            std::shared_ptr<oi::Flow> previous;
            CHECK(runner.swapFlow(0, std::move(next_s), next_text, &from_seq, &previous).ok());
            CHECK(previous != nullptr);
            CHECK(from_seq >= swaps.back().from_seq);
            swaps.push_back({from_seq, i});
            // 在调用 swapFlow 的线程里释放旧流程。
            previous.reset();
        }

        CHECK(runner.flowText(0) == makeFlowJson(kSwaps));

        // 确认最后一次换的值 1000 也真正跑了几件。
        const std::uint64_t target_seq = swaps.back().from_seq + 3;
        CHECK(waitUntil([&] { return last_seq.load(std::memory_order_acquire) >= target_seq; }));

        // 还在运行期间：未改节点 keep 从未重建、从未析构；换下来的 1000 个旧 v 全部在 swapper
        // 线程析构。
        {
            std::lock_guard<std::mutex> lock(g_lifecycle.mutex);
            CHECK(g_lifecycle.steady_created == 1);
            CHECK(g_lifecycle.steady_destroyed == 0);
            CHECK(!g_lifecycle.steady_instance_changed);
            CHECK(g_lifecycle.value_created == 1 + kSwaps);
            CHECK(g_lifecycle.value_destroyed == kSwaps);
            CHECK(g_lifecycle.value_destroy_threads.size() == static_cast<std::size_t>(kSwaps));
            for (const auto& tid : g_lifecycle.value_destroy_threads) {
                CHECK(tid == swapper_tid);
            }
        }

        runner.requestStop();
        runner.wait();
    }

    // runner 退出后，最后留下的那个 keep 和 v 才被析构。
    {
        std::lock_guard<std::mutex> lock(g_lifecycle.mutex);
        CHECK(g_lifecycle.steady_destroyed == 1);
        CHECK(g_lifecycle.value_destroyed == 1001);
    }

    // 校验无漏件（seq 连续）且每件输出严格等于按 from_seq 算出来的期望值。
    CHECK(!observed.empty());
    std::size_t swap_idx = 0;
    for (std::size_t k = 0; k < observed.size(); ++k) {
        const std::uint64_t expected_seq = static_cast<std::uint64_t>(k + 1);
        CHECK(observed[k].seq == expected_seq);
        while (swap_idx + 1 < swaps.size() && swaps[swap_idx + 1].from_seq <= expected_seq) {
            ++swap_idx;
        }
        CHECK(observed[k].value == swaps[swap_idx].value);
    }
    CHECK(observed.back().value == 1000);
}

// 测试 2：正在跑一件（算子阻塞中）时换流程。
void testSwapWhileRunningPart(const oi::Registry& reg, const fs::path& root) {
    g_cam.reset();
    g_gate.reset();
    g_lifecycle.reset();

    const fs::path flow_path = root / "in_flight.json";
    writeFile(flow_path, makeFlowJson(10));

    std::mutex obs_mutex;
    std::vector<std::pair<std::uint64_t, std::int64_t>> observed;
    oi::cli::LiveCallbacks cb;
    cb.on_cycle = [&](const oi::cli::CycleResult& r) {
        std::lock_guard<std::mutex> lock(obs_mutex);
        observed.emplace_back(r.seq, extractOutValue(r));
    };
    oi::cli::LiveRunOptions opts;
    opts.collect_outputs = true;

    oi::cli::LiveRunner runner;
    CHECK(runner.init(makeStationFile(flow_path.u8string()), reg, cb, opts).ok());
    g_gate.armOnce();
    CHECK(runner.start().ok());
    CHECK(g_gate.waitEntered());

    // 工位线程正卡在第 1 件的 ValueOp::run() 里：在另一线程调 swapFlow，它必须等第 1 件做完才返回。
    std::atomic<bool> swap_done{false};
    std::uint64_t from_seq = 0;
    oi::Status swap_st;
    std::thread swapper([&] {
        const std::string next_text = makeFlowJson(99);
        std::unique_ptr<oi::Flow> next_u;
        CHECK(oi::Flow::fromJson(next_text, reg, &next_u, "", runner.flow(0).get()).ok());
        std::shared_ptr<oi::Flow> prev;
        swap_st = runner.swapFlow(0, std::move(next_u), next_text, &from_seq, &prev);
        prev.reset();
        swap_done.store(true, std::memory_order_release);
    });

    // 等 30 ms 确认 swapFlow 确实在等第 1 件完成，没有提前返回。
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK(!swap_done.load(std::memory_order_acquire));

    g_gate.release();
    swapper.join();
    CHECK(swap_st.ok());
    CHECK(from_seq == 2);

    // 等至少跑完第 2 件。
    CHECK(waitUntil([&] {
        std::lock_guard<std::mutex> lock(obs_mutex);
        return observed.size() >= 2;
    }));
    runner.requestStop();
    runner.wait();

    std::lock_guard<std::mutex> lock(obs_mutex);
    CHECK(observed.size() >= 2);
    CHECK(observed[0].first == 1 && observed[0].second == 10);
    CHECK(observed[1].first == 2 && observed[1].second == 99);
}

// 测试 3：等信号拍照工位闲着时换流程（立即返回，下一件用新的）。
void testSwapWhileIdleCommandTrigger(const oi::Registry& reg, const fs::path& root) {
    g_cam.reset();
    g_gate.reset();

    const fs::path flow_path = root / "cmd_idle.json";
    writeFile(flow_path, makeFlowJson(11));

    std::mutex obs_mutex;
    std::vector<std::pair<std::uint64_t, std::int64_t>> observed;
    oi::cli::LiveCallbacks cb;
    cb.on_cycle = [&](const oi::cli::CycleResult& r) {
        std::lock_guard<std::mutex> lock(obs_mutex);
        observed.emplace_back(r.seq, extractOutValue(r));
    };

    std::atomic<std::uint64_t> trig_ids{0};
    oi::cli::LiveRunOptions opts;
    opts.collect_outputs = true;
    opts.trigger_ids = &trig_ids;

    oi::cli::LiveRunner runner;
    CHECK(
        runner
            .init(makeStationFile(flow_path.u8string(), oi::CameraTrigger::kCommand), reg, cb, opts)
            .ok());
    CHECK(runner.start().ok());
    CHECK(waitUntil([&] { return runner.triggerReady(0); }));

    // 还没拍过一件，工位闲着等信号：swapFlow 立即返回且 from_seq == 1。
    const auto t0 = SteadyClock::now();
    const std::string text1 = makeFlowJson(22);
    std::unique_ptr<oi::Flow> next1;
    CHECK(oi::Flow::fromJson(text1, reg, &next1, "", runner.flow(0).get()).ok());
    std::uint64_t from1 = 0;
    std::shared_ptr<oi::Flow> prev1;
    CHECK(runner.swapFlow(0, std::move(next1), text1, &from1, &prev1).ok());
    const auto ms1 =
        std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - t0).count();
    CHECK(ms1 < 200);
    CHECK(from1 == 1);

    // 拍第 1 件：应输出 22。
    std::uint64_t tid = 0;
    CHECK(runner.trigger("s1", &tid) == oi::cli::TriggerReply::kAccepted);
    CHECK(waitUntil([&] {
        std::lock_guard<std::mutex> lock(obs_mutex);
        return observed.size() >= 1;
    }));
    CHECK(waitUntil([&] { return runner.triggerReady(0); }));

    // 闲着再换一次：立即返回且 from_seq == 2。
    const auto t1 = SteadyClock::now();
    const std::string text2 = makeFlowJson(33);
    std::unique_ptr<oi::Flow> next2;
    CHECK(oi::Flow::fromJson(text2, reg, &next2, "", runner.flow(0).get()).ok());
    std::uint64_t from2 = 0;
    std::shared_ptr<oi::Flow> prev2;
    CHECK(runner.swapFlow(0, std::move(next2), text2, &from2, &prev2).ok());
    const auto ms2 =
        std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - t1).count();
    CHECK(ms2 < 200);
    CHECK(from2 == 2);

    // 拍第 2 件：应输出 33。
    CHECK(runner.trigger("s1", &tid) == oi::cli::TriggerReply::kAccepted);
    CHECK(waitUntil([&] {
        std::lock_guard<std::mutex> lock(obs_mutex);
        return observed.size() >= 2;
    }));

    runner.requestStop();
    runner.wait();

    std::lock_guard<std::mutex> lock(obs_mutex);
    CHECK(observed.size() == 2);
    CHECK(observed[0].first == 1 && observed[0].second == 22);
    CHECK(observed[1].first == 2 && observed[1].second == 33);
}

// 测试 4：相机没连上、正在重连时换流程（立即返回，连上后第一件用新的）。
void testSwapWhileCameraReconnecting(const oi::Registry& reg, const fs::path& root) {
    g_cam.reset();
    g_gate.reset();
    {
        std::lock_guard<std::mutex> lock(g_cam.mutex);
        g_cam.online = false;
    }

    const fs::path flow_path = root / "reconnecting.json";
    writeFile(flow_path, makeFlowJson(1));

    std::mutex obs_mutex;
    std::vector<std::pair<std::uint64_t, std::int64_t>> observed;
    oi::cli::LiveCallbacks cb;
    cb.on_cycle = [&](const oi::cli::CycleResult& r) {
        std::lock_guard<std::mutex> lock(obs_mutex);
        observed.emplace_back(r.seq, extractOutValue(r));
    };
    oi::cli::LiveRunOptions opts;
    opts.collect_outputs = true;
    opts.max_cycles = 2;

    oi::cli::LiveRunner runner;
    CHECK(runner
              .init(makeStationFile(flow_path.u8string(), oi::CameraTrigger::kCamera, 40), reg, cb,
                    opts)
              .ok());
    CHECK(runner.start().ok());

    const auto t0 = SteadyClock::now();
    const std::string next_text = makeFlowJson(777);
    std::unique_ptr<oi::Flow> next_u;
    CHECK(oi::Flow::fromJson(next_text, reg, &next_u, "", runner.flow(0).get()).ok());
    std::uint64_t from_seq = 0;
    std::shared_ptr<oi::Flow> prev;
    CHECK(runner.swapFlow(0, std::move(next_u), next_text, &from_seq, &prev).ok());
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - t0).count();
    CHECK(elapsed_ms < 200);
    CHECK(from_seq == 1);

    // 相机上线，第一件应直接用新值 777。
    {
        std::lock_guard<std::mutex> lock(g_cam.mutex);
        g_cam.online = true;
    }
    CHECK(waitUntil([&] { return runner.allFinished(); }));
    runner.wait();

    std::lock_guard<std::mutex> lock(obs_mutex);
    CHECK(observed.size() == 2);
    CHECK(observed[0].first == 1 && observed[0].second == 777);
    CHECK(observed[1].first == 2 && observed[1].second == 777);
}

// 测试 5：还没做过一件（init 后未 start）+ 停的过程中 + 停下以后换流程（均不死锁，1 秒内返回）。
void testSwapBeforeStartDuringAndAfterStop(const oi::Registry& reg, const fs::path& root) {
    g_cam.reset();
    g_gate.reset();

    const fs::path flow_path = root / "stop_cases.json";
    writeFile(flow_path, makeFlowJson(5));

    oi::cli::LiveRunner runner;
    CHECK(runner.init(makeStationFile(flow_path.u8string()), reg).ok());

    // 1. init() 后、start() 前换：from_seq 为 1。
    {
        const std::string t1 = makeFlowJson(6);
        std::unique_ptr<oi::Flow> n1;
        CHECK(oi::Flow::fromJson(t1, reg, &n1, "", runner.flow(0).get()).ok());
        std::uint64_t from_seq = 0;
        std::shared_ptr<oi::Flow> prev;
        CHECK(runner.swapFlow(0, std::move(n1), t1, &from_seq, &prev).ok());
        CHECK(from_seq == 1);
        CHECK(runner.flowText(0) == t1);
    }

    // 2. 停的过程中换：卡住第 1 件后同时 requestStop() 和 swapFlow()，放开后 1 秒内返回。
    g_gate.armOnce();
    CHECK(runner.start().ok());
    CHECK(g_gate.waitEntered());

    runner.requestStop();
    const auto t_during = SteadyClock::now();
    std::atomic<bool> done_during{false};
    oi::Status st_during;
    std::uint64_t from_during = 0;
    std::thread swapper([&] {
        const std::string t2 = makeFlowJson(7);
        std::unique_ptr<oi::Flow> n2;
        CHECK(oi::Flow::fromJson(t2, reg, &n2, "", runner.flow(0).get()).ok());
        std::shared_ptr<oi::Flow> prev;
        st_during = runner.swapFlow(0, std::move(n2), t2, &from_during, &prev);
        done_during.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    g_gate.release();
    swapper.join();
    const auto ms_during =
        std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - t_during)
            .count();
    CHECK(st_during.ok());
    CHECK(done_during.load());
    CHECK(ms_during < 1000);
    CHECK(from_during == 2);

    runner.wait();

    // 3. 完全停下以后再换：不死锁，1 秒内立即返回。
    const auto t_after = SteadyClock::now();
    const std::string t3 = makeFlowJson(8);
    std::unique_ptr<oi::Flow> n3;
    CHECK(oi::Flow::fromJson(t3, reg, &n3, "", runner.flow(0).get()).ok());
    std::uint64_t from_after = 0;
    std::shared_ptr<oi::Flow> prev_after;
    CHECK(runner.swapFlow(0, std::move(n3), t3, &from_after, &prev_after).ok());
    const auto ms_after =
        std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - t_after).count();
    CHECK(ms_after < 1000);
    CHECK(from_after == 2);
    CHECK(runner.flowText(0) == t3);
}

// 测试 6：加载错误信息与 Flow::fromFile 一字不差（含中文路径）及 swapFlow 参数校验。
void testErrorMessagesAndValidation(const oi::Registry& reg, const fs::path& root) {
    g_cam.reset();
    g_gate.reset();

    // 1. 流程文件不存在（中文路径）：错误信息与 Flow::fromFile 完全一致。
    {
        const std::string missing = (root / fs::u8path("中文目录/不存在的流程.json")).u8string();
        std::unique_ptr<oi::Flow> ref_flow;
        const oi::Status ref_st = oi::Flow::fromFile(missing, reg, &ref_flow);

        oi::cli::LiveRunner runner;
        const oi::Status got_st = runner.init(makeStationFile(missing), reg);
        CHECK(got_st.code() == oi::StatusCode::kNotFound);
        CHECK(got_st.code() == ref_st.code());
        CHECK(got_st.message() == "station 's1': load flow failed: " + ref_st.message());
    }

    // 2. 流程 JSON 语法/校验出错（中文路径）：错误信息与 Flow::fromFile 完全一致。
    {
        const fs::path bad_path = root / fs::u8path("中文目录/坏流程.json");
        writeFile(bad_path, "{ not valid json");
        std::unique_ptr<oi::Flow> ref_flow;
        const oi::Status ref_st = oi::Flow::fromFile(bad_path.u8string(), reg, &ref_flow);

        oi::cli::LiveRunner runner;
        const oi::Status got_st = runner.init(makeStationFile(bad_path.u8string()), reg);
        CHECK(got_st.code() == ref_st.code());
        CHECK(got_st.message() == "station 's1': load flow failed: " + ref_st.message());
    }

    // 3. swapFlow 参数校验：未 init()、index 越界、next 为空、输入端口不一致。
    {
        oi::cli::LiveRunner uninit_runner;
        std::unique_ptr<oi::Flow> dummy;
        CHECK(oi::Flow::fromJson(makeFlowJson(1), reg, &dummy).ok());
        std::uint64_t from_seq = 0;
        std::shared_ptr<oi::Flow> prev;
        CHECK(
            uninit_runner.swapFlow(0, std::move(dummy), makeFlowJson(1), &from_seq, &prev).code() ==
            oi::StatusCode::kFailedPrecondition);
    }

    {
        const fs::path good_path = root / fs::u8path("中文目录/正常流程.json");
        const std::string orig_text = makeFlowJson(42);
        writeFile(good_path, orig_text);

        oi::cli::LiveRunner runner;
        CHECK(runner.init(makeStationFile(good_path.u8string()), reg).ok());
        CHECK(runner.flowText(0) == orig_text);

        std::uint64_t from_seq = 0;
        std::shared_ptr<oi::Flow> prev;
        std::unique_ptr<oi::Flow> f_ok;
        CHECK(oi::Flow::fromJson(makeFlowJson(43), reg, &f_ok).ok());
        CHECK(runner.swapFlow(1, std::move(f_ok), makeFlowJson(43), &from_seq, &prev).code() ==
              oi::StatusCode::kInvalidArgument);
        CHECK(runner.swapFlow(0, nullptr, "", &from_seq, &prev).code() ==
              oi::StatusCode::kInvalidArgument);

        // 新流程输入名不同（"image2" vs "image"）：拒绝替换，当前流程和原文都不变。
        const std::string bad_in_text = makeFlowJson(44, "image2", "Image");
        std::unique_ptr<oi::Flow> f_bad_in;
        CHECK(oi::Flow::fromJson(bad_in_text, reg, &f_bad_in).ok());
        const auto before_flow = runner.flow(0);
        CHECK(runner.swapFlow(0, std::move(f_bad_in), bad_in_text, &from_seq, &prev).code() ==
              oi::StatusCode::kInvalidArgument);
        CHECK(runner.flow(0).get() == before_flow.get());
        CHECK(runner.flowText(0) == orig_text);
    }
}

}  // namespace

int main() {
    const oi::Registry reg = makeRegistry();
    std::random_device rd;
    const std::uint64_t nonce =
        (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd()) ^
        static_cast<std::uint64_t>(SteadyClock::now().time_since_epoch().count());
    const fs::path root =
        fs::temp_directory_path() / fs::u8path("oi_live_swap_测试_" + std::to_string(nonce));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);

    testContinuous1000Swaps(reg, root);
    testSwapWhileRunningPart(reg, root);
    testSwapWhileIdleCommandTrigger(reg, root);
    testSwapWhileCameraReconnecting(reg, root);
    testSwapBeforeStartDuringAndAfterStop(reg, root);
    testErrorMessagesAndValidation(reg, root);

    fs::remove_all(root, ec);
    std::cout << (g_failures.load() == 0 ? "all tests passed" : "FAILED") << " ("
              << g_failures.load() << " failures)\n";
    return g_failures.load();
}
