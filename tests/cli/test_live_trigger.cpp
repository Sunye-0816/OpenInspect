// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 等信号拍照（LiveRunner::trigger，任务 034）的测试，只依赖核心。相机是假的，照真相机的样子做：设成
// 软件触发以后，执行一次 TriggerSoftware 过一会儿才到一帧，重新开始采集时没到的帧作废。每帧的
// 前两个像素写着它是第几次触发拍的，流程把这个数读出来当测量值，图和信号有没有错位一看就知道。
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
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "live_runner.h"
#include "oi/camera.h"
#include "oi/registry.h"
#include "oi/station.h"

namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using namespace oi::cli;

std::atomic<int> g_failures{0};

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

bool waitUntil(const std::function<bool()>& pred, int timeout_ms = 10000) {
    const auto deadline = Clock::now() + milliseconds(timeout_ms);
    while (!pred()) {
        if (Clock::now() >= deadline) return false;
        std::this_thread::sleep_for(milliseconds(1));
    }
    return true;
}

std::int64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
        .count();
}

// 假相机的设定和记录，每个测试从头来。
struct Fake {
    std::mutex mutex;
    int exposure_ms = 0;      // 触发以后多久到图
    int lose = 0;             // 接下来这么多次触发不出图
    int late_ms = 0;          // 大于 0 时，“不出图”改成晚这么久才到
    bool unplugged = false;   // 断开：取图、触发都返回 kUnavailable，打开失败
    bool has_trigger = true;  // 相机支不支持触发
    int stray = 0;            // 没人触发、已经到了的帧数
    int fail_starts = 0;      // 接下来这么多次 start() 失败
    std::atomic<int> flow_ms{0};
    std::vector<std::string> features;  // “名字=值”，按设的顺序
    std::uint16_t shots = 0;            // 收到过几次 TriggerSoftware
    int starts = 0;
};
Fake* g_fake = nullptr;

class FakeCamera final : public oi::ICamera {
public:
    oi::CameraDeviceInfo device() const override { return {}; }
    oi::Status setFeature(const std::string& name, const std::string& value) override {
        std::lock_guard<std::mutex> lock(g_fake->mutex);
        if (!g_fake->has_trigger && name.compare(0, 7, "Trigger") == 0) {
            return {oi::StatusCode::kNotFound, "no feature " + name};
        }
        g_fake->features.push_back(name + "=" + value);
        return oi::Status::Ok();
    }
    oi::Status getFeature(const std::string&, std::string*) override {
        return {oi::StatusCode::kNotFound, ""};
    }
    oi::Status executeCommand(const std::string& name) override {
        CHECK(name == "TriggerSoftware");
        std::lock_guard<std::mutex> lock(g_fake->mutex);
        if (g_fake->unplugged) return {oi::StatusCode::kUnavailable, "unplugged"};
        ++g_fake->shots;
        int delay_ms = g_fake->exposure_ms;
        if (g_fake->lose > 0) {
            --g_fake->lose;
            if (g_fake->late_ms == 0) return oi::Status::Ok();
            delay_ms = g_fake->late_ms;
        }
        coming_.push_back({Clock::now() + milliseconds(delay_ms), g_fake->shots});
        return oi::Status::Ok();
    }
    oi::Status start() override {
        std::lock_guard<std::mutex> lock(g_fake->mutex);
        coming_.clear();
        ++g_fake->starts;
        if (g_fake->fail_starts > 0) {
            --g_fake->fail_starts;
            return {oi::StatusCode::kUnavailable, "cannot start"};
        }
        return oi::Status::Ok();
    }
    oi::Status stop() override { return oi::Status::Ok(); }
    oi::Status grab(int timeout_ms, oi::Frame* out) override {
        const auto deadline = Clock::now() + milliseconds(timeout_ms);
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(g_fake->mutex);
                if (g_fake->unplugged) return {oi::StatusCode::kUnavailable, "unplugged"};
                if (g_fake->stray > 0) {
                    --g_fake->stray;
                    fill(0xFFFF, out);
                    return oi::Status::Ok();
                }
                if (!coming_.empty() && coming_.front().due <= Clock::now()) {
                    fill(coming_.front().shot, out);
                    coming_.pop_front();
                    return oi::Status::Ok();
                }
            }
            if (Clock::now() >= deadline) return {oi::StatusCode::kDeadlineExceeded, "timeout"};
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    }

private:
    struct Coming {
        Clock::time_point due;
        std::uint16_t shot;
    };
    void fill(std::uint16_t shot, oi::Frame* out) {
        out->image = oi::Image::allocate(8, 2, 1, oi::PixelDepth::kU8);
        std::memcpy(out->image.data.get(), &shot, sizeof(shot));
        out->image.timestamp_ns = nowNs();
        out->frame_id = shot;
    }
    std::deque<Coming> coming_;
};

class FakeDriver final : public oi::ICameraDriver {
public:
    oi::CameraDriverInfo info() const override {
        oi::CameraDriverInfo info;
        info.name = "acquire.fake_trigger";
        info.version = "0.1.0";
        info.license = "Apache-2.0";
        return info;
    }
    bool available() const override { return true; }
    oi::Status enumerate(std::vector<oi::CameraDeviceInfo>*) override { return oi::Status::Ok(); }
    oi::Status open(const oi::CameraOpenSpec&, std::unique_ptr<oi::ICamera>* out) override {
        std::lock_guard<std::mutex> lock(g_fake->mutex);
        if (g_fake->unplugged) return {oi::StatusCode::kNotFound, "unplugged"};
        *out = std::make_unique<FakeCamera>();
        return oi::Status::Ok();
    }
};

// 把图里写的“第几次触发”读出来当测量值。
class ShotOp final : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo info;
        info.name = "test.shot";
        info.version = "0.1.0";
        info.license = "Apache-2.0";
        info.inputs = {{"image", "Image"}};
        info.outputs = {{"measurements", "std::vector<Measurement>"}};
        return info;
    }
    oi::Status init(const oi::Params&) override { return oi::Status::Ok(); }
    oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                   const std::vector<std::string>& out) override {
        std::uint16_t shot = 0;
        std::memcpy(&shot, ctx.get<oi::Image>(in[0])->data.get(), sizeof(shot));
        std::this_thread::sleep_for(milliseconds(g_fake->flow_ms));
        oi::Measurement m;
        m.name = "shot";
        m.value = shot;
        m.verdict = oi::Verdict::kPass;
        ctx.set(out[0], std::vector<oi::Measurement>{m});
        return oi::Status::Ok();
    }
};

oi::Registry& registry() {
    static oi::Registry r;
    return r;
}

std::string flowPath() {
    static const std::string path = [] {
        const auto p = std::filesystem::temp_directory_path() /
                       ("oi_live_trigger_" + std::to_string(nowNs()) + ".json");
        std::ofstream(p) << R"({"format": "openinspect.flow", "version": 1,
  "inputs": [{"name": "image", "type": "Image"}],
  "nodes": [{"id": "shot", "op": "test.shot", "inputs": {"image": "input.image"}}],
  "outputs": ["shot.measurements"]})";
        return p.u8string();
    }();
    return path;
}

oi::StationFile stationFile(int grab_timeout_ms) {
    oi::StationConfig cfg;
    cfg.id = "top";
    cfg.flow_path = flowPath();
    cfg.grab_timeout_ms = grab_timeout_ms;
    cfg.reconnect_interval_ms = 20;
    oi::StationCamera camera;
    camera.input = "image";
    camera.driver = "acquire.fake_trigger";
    camera.open.id = "cam";
    camera.trigger = oi::CameraTrigger::kCommand;
    cfg.cameras.push_back(camera);
    oi::StationFile file;
    file.stations.push_back(cfg);
    return file;
}

// 一个跑着的引擎，按发生的顺序记下每件事。
struct Line {
    explicit Line(int grab_timeout_ms = 5000) : file(stationFile(grab_timeout_ms)) {
        g_fake = &fake;
    }
    ~Line() { finish(); }

    oi::Status start() {
        LiveCallbacks callbacks;
        callbacks.on_cycle = [this](const CycleResult& r) {
            const auto& m = std::get<std::vector<oi::Measurement>>(r.outputs.at(0).second);
            add("cycle " + std::to_string(r.trigger_id) + " shot " +
                std::to_string(static_cast<int>(m.at(0).value)));
            if (after_cycle) after_cycle();
        };
        callbacks.on_camera_event = [this](const CameraEvent& e) {
            add(e.kind == CameraEventKind::kConnected ? "connected" : "lost");
        };
        callbacks.on_trigger_event = [this](const TriggerEvent& e) {
            CHECK(e.station_id == "top");
            switch (e.kind) {
                case TriggerEventKind::kReady:
                    return add("ready");
                case TriggerEventKind::kNotReady:
                    return add("not ready");
                case TriggerEventKind::kCaptured:
                    return add("captured " + std::to_string(e.trigger_id));
                case TriggerEventKind::kMissed:
                    add("missed " + std::to_string(e.trigger_id) +
                        (e.miss == TriggerMiss::kNoImage ? " no image" : " not ready"));
                    if (after_miss) after_miss();
            }
        };
        LiveRunOptions options;
        options.collect_outputs = true;
        options.trigger_ids = &ids;
        options.take_part_id = [this](const std::string&, std::int64_t time_ns) {
            part_time_ns = time_ns;
            return std::string();
        };
        const oi::Status st = runner.init(file, registry(), std::move(callbacks), options);
        return st.ok() ? runner.start() : st;
    }
    bool ready() {
        return waitUntil([this] { return runner.triggerReady(0); });
    }
    TriggerReply shoot() {
        std::uint64_t id = 0;
        return runner.trigger("top", &id);
    }
    void add(const std::string& what) {
        std::lock_guard<std::mutex> lock(mutex);
        events.push_back(what);
    }
    std::size_t count(const std::string& prefix) {
        std::lock_guard<std::mutex> lock(mutex);
        std::size_t n = 0;
        for (const auto& e : events) n += e.compare(0, prefix.size(), prefix) == 0 ? 1 : 0;
        return n;
    }
    bool waitFor(const std::string& what) {
        const bool found = waitUntil([&] { return count(what) > 0; });
        if (!found) std::cerr << "never happened: " << what << "\n";
        return found;
    }
    void finish() {
        runner.requestStop();
        runner.wait();
    }
    void expect(const std::vector<std::string>& want, int line) {
        std::lock_guard<std::mutex> lock(mutex);
        if (events == want) return;
        ++g_failures;
        std::cerr << __FILE__ << ":" << line << ": unexpected events:\n";
        for (const auto& e : events) std::cerr << "    " << e << "\n";
    }

    Fake fake;
    oi::StationFile file;
    std::atomic<std::uint64_t> ids{0};
    std::function<void()> after_cycle, after_miss;  // 在工位线程里调用
    std::atomic<std::int64_t> part_time_ns{0};
    std::mutex mutex;
    std::vector<std::string> events;
    LiveRunner runner;  // 最后声明，最先析构
};

void testSetup() {
    {
        // 没有地方收信号（oi_cli live）。
        Line line;
        LiveRunner runner;
        const oi::Status st = runner.init(line.file, registry());
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
        CHECK(st.message().find("'top'") != std::string::npos);
        CHECK(st.message().find("oi_station") != std::string::npos);
    }
    {
        // 工位文件里写的触发设置被盖掉，写了 TriggerSelector 时用写的那个。
        Line line;
        line.file.stations[0].cameras[0].features = {{"ExposureTime", "100"},
                                                     {"TriggerSelector", "FrameBurstStart"},
                                                     {"TriggerMode", "Off"},
                                                     {"TriggerSource", "Line1"}};
        CHECK(line.start().ok());
        CHECK(line.ready());
        const std::vector<std::string> want = {
            "ExposureTime=100", "TriggerSelector=FrameBurstStart",
            "TriggerMode=Off",  "TriggerSource=Line1",
            "TriggerMode=On",   "TriggerSource=Software"};
        CHECK(line.fake.features == want);
        std::uint64_t id = 0;
        CHECK(line.runner.trigger("nope", &id) == TriggerReply::kNoStation);
    }
    {
        // 相机不支持触发：启动就报错。
        Line line;
        line.fake.has_trigger = false;
        const oi::Status st = line.start();
        CHECK(!st.ok());
        CHECK(st.message().find("'top'") != std::string::npos);
        CHECK(st.message().find("TriggerMode") != std::string::npos);
        CHECK(line.shoot() == TriggerReply::kNoStation);
    }
    {
        // 不是等信号拍照的工位。
        Line line;
        line.file.stations[0].cameras[0].trigger = oi::CameraTrigger::kCamera;
        CHECK(line.start().ok());
        CHECK(line.shoot() == TriggerReply::kNotCommand);
        CHECK(!line.runner.triggerReady(0));
        line.finish();
        CHECK(line.count("ready") + line.count("not ready") == 0);
        CHECK(line.fake.features.empty());
        CHECK(line.runner.totalStats()[0].missed_triggers == 0);
    }
}

// 一个信号一张图，没有信号时来的图不检测。
void testOneShotPerSignal() {
    Line line;
    line.fake.exposure_ms = 5;
    CHECK(line.start().ok());
    CHECK(line.ready());
    {
        std::lock_guard<std::mutex> lock(line.fake.mutex);
        line.fake.stray = 3;
    }
    CHECK(waitUntil([&] {
        std::lock_guard<std::mutex> lock(line.fake.mutex);
        return line.fake.stray == 0;
    }));
    const std::int64_t before = nowNs();
    CHECK(line.shoot() == TriggerReply::kAccepted);
    const std::int64_t after = nowNs();
    CHECK(line.waitFor("cycle 1"));
    // 工件编号按收到信号的时间对应，不按图到的时间。
    CHECK(line.part_time_ns >= before && line.part_time_ns <= after);

    CHECK(line.ready());
    {
        std::lock_guard<std::mutex> lock(line.fake.mutex);
        line.fake.stray = 2;  // 刚好在信号之前到的
    }
    CHECK(line.shoot() == TriggerReply::kAccepted);
    CHECK(line.waitFor("cycle 2"));
    line.finish();
    line.expect({"connected", "ready", "not ready", "captured 1", "cycle 1 shot 1", "ready",
                 "not ready", "captured 2", "cycle 2 shot 2", "ready", "not ready"},
                __LINE__);
    const auto stats = line.runner.totalStats()[0];
    CHECK(stats.cycles == 2 && stats.pass_count == 2);
    CHECK(stats.missed_triggers == 0 && stats.dropped_frames == 0);
}

// 拍的时候、跑流程的时候再来信号都不收，也不留着以后拍。
void testBusy() {
    Line line;
    line.fake.exposure_ms = 200;
    line.fake.flow_ms = 200;
    CHECK(line.start().ok());
    CHECK(line.ready());
    CHECK(line.shoot() == TriggerReply::kAccepted);
    CHECK(line.shoot() == TriggerReply::kBusy);
    CHECK(!line.runner.triggerReady(0));
    CHECK(line.waitFor("captured 1"));
    CHECK(line.shoot() == TriggerReply::kBusy);
    CHECK(line.waitFor("cycle 1"));
    std::this_thread::sleep_for(milliseconds(100));
    line.finish();
    CHECK(line.fake.shots == 1);
    CHECK(line.count("cycle") == 1);
    CHECK(line.runner.takeIntervalStats()[0].missed_triggers == 2);
    CHECK(line.runner.totalStats()[0].missed_triggers == 2);
}

// 没收到图：答复，重新开始采集，迟到的图不算到下一件上。
void testNoImage() {
    Line line(300);
    line.fake.lose = 1;
    line.fake.late_ms = 400;
    // 收到“没拍成”马上重拍，不会被拒绝。
    TriggerReply again = TriggerReply::kBusy;
    line.after_miss = [&] { again = line.shoot(); };
    CHECK(line.start().ok());
    CHECK(line.ready());
    CHECK(line.shoot() == TriggerReply::kAccepted);
    CHECK(line.waitFor("cycle 2"));
    std::this_thread::sleep_for(milliseconds(450));
    line.finish();
    CHECK(again == TriggerReply::kAccepted);
    CHECK(line.fake.starts == 2);
    line.expect({"connected", "ready", "not ready", "missed 1 no image", "ready", "not ready",
                 "captured 2", "cycle 2 shot 2", "ready", "not ready"},
                __LINE__);
    CHECK(line.runner.totalStats()[0].missed_triggers == 1);

    // 重新开始采集失败：当作断开，重连。
    Line broken(300);
    broken.fake.lose = 1;
    CHECK(broken.start().ok());
    CHECK(broken.ready());
    {
        std::lock_guard<std::mutex> lock(broken.fake.mutex);
        broken.fake.fail_starts = 1;
    }
    CHECK(broken.shoot() == TriggerReply::kAccepted);
    CHECK(broken.waitFor("lost"));
    CHECK(broken.ready());
    CHECK(broken.shoot() == TriggerReply::kAccepted);
    CHECK(broken.waitFor("cycle 2"));
    broken.finish();
    broken.expect({"connected", "ready", "not ready", "missed 1 no image", "lost", "connected",
                   "ready", "not ready", "captured 2", "cycle 2 shot 2", "ready", "not ready"},
                  __LINE__);
}

void unplug(Line& line, bool unplugged) {
    std::lock_guard<std::mutex> lock(line.fake.mutex);
    line.fake.unplugged = unplugged;
}

void testDisconnect() {
    Line line;
    line.fake.exposure_ms = 3000;
    CHECK(line.start().ok());
    CHECK(line.ready());
    // 等着的时候断开：马上发现，不收信号。
    unplug(line, true);
    CHECK(line.waitFor("lost"));
    CHECK(line.shoot() == TriggerReply::kNotReady);
    unplug(line, false);
    CHECK(line.ready());
    // 拍的时候断开：收下的信号答复“没拍成”。
    CHECK(line.shoot() == TriggerReply::kAccepted);
    CHECK(waitUntil([&] {
        std::lock_guard<std::mutex> lock(line.fake.mutex);
        return line.fake.shots == 1;
    }));
    unplug(line, true);
    CHECK(line.waitFor("missed 1 not ready"));
    unplug(line, false);
    CHECK(line.ready());
    line.finish();
    line.expect({"connected", "ready", "not ready", "lost", "connected", "ready", "not ready",
                 "missed 1 not ready", "lost", "connected", "ready", "not ready"},
                __LINE__);
    const auto stats = line.runner.totalStats()[0];
    CHECK(stats.missed_triggers == 2 && stats.reconnect_count == 2 && stats.cycles == 0);

    // 启动时相机还没上电。
    Line cold;
    cold.fake.unplugged = true;
    CHECK(cold.start().ok());
    CHECK(cold.shoot() == TriggerReply::kNotReady);
    unplug(cold, false);
    CHECK(cold.ready());
    CHECK(cold.shoot() == TriggerReply::kAccepted);
    CHECK(cold.waitFor("cycle 1"));
}

void testStop() {
    Line line(60000);
    line.fake.exposure_ms = 50000;
    CHECK(line.start().ok());
    CHECK(line.ready());
    CHECK(line.shoot() == TriggerReply::kAccepted);
    const auto begin = Clock::now();
    line.finish();
    CHECK(Clock::now() - begin < std::chrono::seconds(10));  // 不等满 grab_timeout_ms
    CHECK(line.count("missed 1 not ready") == 1);
    CHECK(line.shoot() == TriggerReply::kNotReady);
    CHECK(!line.runner.triggerReady(0));
}

// 收到上一件的结果马上给下一个信号，连着 3000 件：每件都收下，图和信号一一对应。
void testChain() {
    Line line;
    constexpr std::uint64_t kParts = 3000;
    std::atomic<int> refused{0};
    line.after_cycle = [&] {
        if (line.ids < kParts && line.shoot() != TriggerReply::kAccepted) ++refused;
    };
    CHECK(line.start().ok());
    CHECK(line.ready());
    CHECK(line.shoot() == TriggerReply::kAccepted);
    CHECK(waitUntil([&] { return line.count("cycle") >= kParts; }, 60000));
    line.finish();
    CHECK(refused == 0);
    std::uint64_t next = 0;
    for (const auto& e : line.events) {
        if (e.compare(0, 5, "cycle") != 0) continue;
        const std::string n = std::to_string(++next);
        CHECK(e == "cycle " + n + " shot " + n);
    }
    CHECK(next == kParts);
}

// 几个线程抢着给信号，中间还丢图、断线：收下的每个信号正好一个结果。
void testRace() {
    Line line(30);
    CHECK(line.start().ok());
    std::atomic<bool> done{false};
    std::atomic<std::uint64_t> accepted{0}, refused{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&] {
            while (!done) {
                ++(line.shoot() == TriggerReply::kAccepted ? accepted : refused);
                std::this_thread::sleep_for(std::chrono::microseconds(300));
            }
        });
    }
    for (int i = 0; i < 10; ++i) {
        std::this_thread::sleep_for(milliseconds(40));
        {
            std::lock_guard<std::mutex> lock(line.fake.mutex);
            line.fake.lose = 1;
        }
        std::this_thread::sleep_for(milliseconds(40));
        unplug(line, true);
        std::this_thread::sleep_for(milliseconds(10));
        unplug(line, false);
    }
    line.finish();
    done = true;
    for (auto& t : threads) t.join();
    const std::uint64_t cycles = line.count("cycle"), missed = line.count("missed");
    CHECK(accepted == line.ids);
    CHECK(cycles + missed == accepted);
    CHECK(cycles > 0 && missed > 0);
    std::vector<bool> answered(static_cast<std::size_t>(accepted) + 1, false);
    for (const auto& e : line.events) {
        const std::size_t space = e.find(' ');
        if (e.compare(0, 5, "cycle") != 0 && e.compare(0, 6, "missed") != 0) continue;
        const auto id = static_cast<std::size_t>(std::stoull(e.substr(space + 1)));
        CHECK(id >= 1 && id < answered.size() && !answered[id]);
        if (id < answered.size()) answered[id] = true;
    }
    const auto stats = line.runner.totalStats()[0];
    CHECK(stats.cycles == cycles);
    CHECK(stats.missed_triggers == missed + refused);
}

}  // namespace

int main() {
    CHECK(registry()
              .addCameraDriver([]() -> std::unique_ptr<oi::ICameraDriver> {
                  return std::make_unique<FakeDriver>();
              })
              .ok());
    CHECK(registry()
              .add([]() -> std::unique_ptr<oi::IOperator> { return std::make_unique<ShotOp>(); })
              .ok());
    testSetup();
    testOneShotPerSignal();
    testBusy();
    testNoImage();
    testDisconnect();
    testStop();
    testChain();
    testRace();
    std::error_code ec;
    std::filesystem::remove(std::filesystem::u8path(flowPath()), ec);
    if (g_failures == 0) std::cout << "all live trigger tests passed\n";
    return g_failures;
}
