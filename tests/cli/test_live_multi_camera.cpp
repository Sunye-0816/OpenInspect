// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <thread>

#include "fake_cameras.h"

namespace {
using namespace oi;
using namespace oi::cli;
using namespace std::chrono;
using fake::Clock;
#define CHECK(x)                                                     \
    do {                                                             \
        if (!(x)) {                                                  \
            std::cerr << "failed line " << __LINE__ << ": " #x "\n"; \
            std::abort();                                            \
        }                                                            \
    } while (false)

bool until(const std::function<bool()>& pred) {
    auto end = Clock::now() + seconds(5);
    while (!pred()) {
        if (Clock::now() > end) return false;
        std::this_thread::sleep_for(milliseconds(1));
    }
    return true;
}

int cameras;
std::atomic<int> calls, slow;
class Compare final : public IOperator {
public:
    OperatorInfo info() const override {
        OperatorInfo op;
        op.name = "test.compare";
        op.version = "1.0.0";
        op.license = "Apache-2.0";
        for (int i = 0; i < cameras; i++) op.inputs.push_back({"cam" + std::to_string(i), "Image"});
        op.outputs = {{"number", "std::int64_t"}};
        return op;
    }
    Status init(const Params&) override { return Status::Ok(); }
    Status run(Context& ctx, const std::vector<std::string>& in,
               const std::vector<std::string>& out) override {
        const int n = fake::number(*ctx.get<Image>(in.front()), 0);
        CHECK(n > 0 && static_cast<int>(in.size()) == cameras);
        int i = 0;
        for (auto& key : in) {
            auto& img = *ctx.get<Image>(key);
            int actual = fake::number(img, i);
            if (actual != n)
                std::cerr << "cam" << i << " expected " << n << " got " << actual
                          << " first timestamp " << ctx.get<Image>(in.front())->timestamp_ns
                          << " this timestamp " << img.timestamp_ns << " now " << fake::nowNs()
                          << "\n";
            CHECK(actual == n);
            ++i;
        }
        if (slow && n % 7 == 1) std::this_thread::sleep_for(milliseconds(slow.load()));
        ++calls;
        ctx.set(out.front(), static_cast<std::int64_t>(n));
        return Status::Ok();
    }
};

struct Reply {
    std::uint64_t id;
    int part;
    std::vector<std::string> missing;
    Clock::time_point time = Clock::now();
};
struct Line : fake::Bank {
    std::atomic<std::uint64_t> ids{0};
    std::atomic<int> lost{0}, logs{0}, warnings{0};
    std::int64_t taken = 0;
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Reply> replies;
    LiveRunner runner;
    explicit Line(int count, bool command = true) : Bank(count) {
        calls = 0;
        slow = 0;
        cameras = count;
        CHECK(
            registry.add([]() -> std::unique_ptr<IOperator> { return std::make_unique<Compare>(); })
                .ok());
        const auto path = std::filesystem::temp_directory_path() /
                          ("oi_multi_" + std::to_string(fake::nowNs()) + ".json");
        cfg.flow_path = path.u8string();
        std::ofstream f(path);
        f << R"({"format":"openinspect.flow","version":1,"inputs":[)";
        std::string ports;
        for (auto& cam : cfg.cameras) {
            if (command) cam.trigger = CameraTrigger::kCommand;
            if (!ports.empty()) {
                f << ",";
                ports += ",";
            }
            f << R"({"type":"Image","name":")" << cam.input << R"("})";
            ports += "\"" + cam.input + "\":\"input." + cam.input + "\"";
        }
        f << R"(],"nodes":[{"id":"check","op":"test.compare","inputs":{)" << ports
          << R"(}}],"outputs":["check.number"]})";
    }
    ~Line() {
        stop();
        std::filesystem::remove(std::filesystem::u8path(cfg.flow_path));
    }
    void stop() {
        auto t = Clock::now();
        runner.requestStop();
        runner.wait();
        CHECK(Clock::now() - t < seconds(1));
    }
    void add(Reply reply) {
        std::lock_guard<std::mutex> lock(mutex);
        replies.push_back(std::move(reply));
        cv.notify_one();
    }
    Reply next() {
        std::unique_lock<std::mutex> lock(mutex);
        CHECK(cv.wait_for(lock, seconds(5), [&] { return !replies.empty(); }));
        auto r = replies.front();
        replies.pop_front();
        return r;
    }
    Status init() {
        StationFile file;
        file.stations = {cfg};
        LiveRunOptions opts;
        opts.trigger_ids = &ids;
        opts.collect_outputs = true;
        opts.take_part_id = [&](const std::string&, std::int64_t ns) {
            taken = ns;
            return "";
        };
        LiveCallbacks cb;
        cb.on_cycle = [&](const CycleResult& r) {
            CHECK(r.outcome != CycleOutcome::kError && r.images.size() == cfg.cameras.size());
            CHECK(r.image.data == r.images.front().image.data &&
                  r.frame_id == r.images.front().frame_id);
            const int n = static_cast<int>(std::get<std::int64_t>(r.outputs.at(0).second));
            auto first = r.image.timestamp_ns;
            int i = 0;
            for (auto& item : r.images) {
                CHECK(item.input == "cam" + std::to_string(i));
                CHECK(fake::number(item.image, i++) == n);
                first = std::min(first, item.image.timestamp_ns);
            }
            for (auto& item : r.images)
                CHECK(item.offset_ms == static_cast<double>(item.image.timestamp_ns - first) / 1e6);
            CHECK(r.trigger_id ? taken <= first : taken == first);
            if (r.trigger_id) CHECK(runner.triggerReady(0));
            add({r.trigger_id, n, {}});
        };
        cb.on_camera_event = [&](const CameraEvent& e) {
            CHECK(!e.input.empty());
            if (e.kind == CameraEventKind::kDisconnected) ++lost;
        };
        cb.on_pairing_log = [&](const std::string& msg) {
            if (msg.find("pair_window_ms") != std::string::npos)
                ++warnings;
            else
                ++logs;
        };
        cb.on_trigger_event = [&](const TriggerEvent& e) {
            if (e.kind == TriggerEventKind::kMissed)
                add({e.trigger_id, e.miss == TriggerMiss::kNoImage ? 0 : -1, e.missing});
        };
        return runner.init(file, registry, cb, opts);
    }
    void start() {
        auto st = init();
        if (!st.ok()) std::cerr << st.message() << "\n";
        CHECK(st.ok() && runner.start().ok());
    }
    void ready() {
        CHECK(until([&] { return runner.triggerReady(0); }));
    }
    void shoot() {
        std::uint64_t id = 0;
        CHECK(runner.trigger("box", &id) == TriggerReply::kAccepted);
    }
};

void command(int count, int total) {
    Line line(count);
    line.cfg.grab_timeout_ms = 25;
    line.start();
    line.ready();
    std::mt19937 random(40);
    int missed = 0;
    for (int n = 1; n <= total; ++n) {
        auto i = random() % static_cast<unsigned>(count);
        bool miss = n > 200 && (n == 203 || n == 208 || random() % 101 == 0);
        // 迟到帧在超时后仍排队，不能让调度抖动的几毫秒决定测试成败。
        if (miss) line.camera[i].delay_ms = (n % 2 ? 1000 : -1);
        line.shoot();
        auto r = line.next();
        CHECK(r.id == static_cast<std::uint64_t>(n));
        if (miss) {
            CHECK(r.part == 0 && r.missing == std::vector<std::string>{"cam" + std::to_string(i)});
            for (int j = 0; j < count; ++j) {
                auto& sensor = line.camera[j];
                std::lock_guard<std::mutex> lock(sensor.mutex);
                CHECK(sensor.queue.empty());
                CHECK(sensor.starts == missed + 2);
            }
            line.camera[i].delay_ms = 0;
            ++missed;
        } else
            CHECK(r.part == n);
    }
    line.stop();
    CHECK(!line.runner.pairing(0));
    CHECK(line.runner.totalStats()[0].dropped_frames == 0);
    CHECK(calls == total - missed &&
          line.runner.totalStats()[0].missed_triggers == static_cast<std::uint64_t>(missed));
    for (int i = 0; i < count; i++) CHECK(line.camera[i].starts == missed + 1);
}

// 侧相机时间戳比主相机早 100 ms。延迟从两者中最早的时刻算起，与相机排列无关。
void earliestImageLatency() {
    Line line(2, false);
    line.cfg.pair_window_ms = 500;
    line.start();
    CHECK(until([&] { return line.camera[1].reads >= 2; }));
    const auto now = fake::nowNs();
    const auto first = now - 100'000'000;
    line.camera[0].send(1, now);
    line.camera[1].send(1, first);
    CHECK(line.next().part == 1);
    const auto after = fake::nowNs();
    line.stop();
    const auto stats = line.runner.totalStats();
    CHECK(stats.front().timing_count == 1);
    CHECK(stats.front().latency_ms.max >= 100.0);
    CHECK(stats.front().latency_ms.max <= static_cast<double>(after - first) / 1e6);
}

void wired(int total) {
    Line line(3, false);
    line.cfg.pair_window_ms = 50;
    slow = 1;
    line.start();
    CHECK(until([&] { return line.camera[2].reads >= 2; }));
    std::mt19937 random(41);
    std::vector<int> absent;
    // 虚拟机刚启动时，倒推一万件会得到负数，误走“没有时间戳”的分支。
    // 用独立的正时间轴。最后一件齐全，避免等待模拟时钟走到队尾。
    auto t = fake::nowNs() + 1000000000;
    int missed = 0;
    for (int i = 1; i <= total; ++i) {
        const int skip = i < total && random() % 9 == 0 ? static_cast<int>(random() % 3) : -1;
        absent.push_back(skip);
        if (skip >= 0) ++missed;
        for (int j = 0; j < 3; ++j)
            if (j != skip) line.camera[j].send(i, t + static_cast<int>(random() % 50000001));
        t += 100000000;
    }
    for (int n = 1; n <= total; ++n) {
        auto r = line.next();
        CHECK(r.id == 0);
        int skip = absent[static_cast<std::size_t>(n - 1)];
        if (skip < 0)
            CHECK(r.part == n);
        else
            CHECK(r.part == 0 &&
                  r.missing == std::vector<std::string>{"cam" + std::to_string(skip)});
    }
    line.stop();
    auto stats = line.runner.pairing(0);
    CHECK(stats && *stats->max_offset_ms <= 50 && *stats->min_interval_ms < 100);
    CHECK(line.warnings == 1 && line.logs > 0 && line.logs < missed);
    CHECK(calls == total - missed &&
          line.runner.totalStats()[0].missed_triggers == static_cast<std::uint64_t>(missed));
}
void restartFailure(bool fail_stop) {
    Line line(2);
    line.cfg.grab_timeout_ms = 30;
    line.start();
    line.ready();
    auto& sensor = line.camera[1];
    sensor.fail_stop = fail_stop;
    sensor.fail_start = !fail_stop;
    sensor.delay_ms = -1;
    line.shoot();
    auto reply = line.next();
    CHECK(reply.id == 1 && reply.part == 0 && line.lost == 1);
    sensor.fail_start = false;
    sensor.fail_stop = false;
    sensor.delay_ms = 0;
    line.ready();
    line.shoot();
    CHECK(line.next().part == 2 && line.camera[0].opens == 1);
}

void outage() {
    Line line(3);
    auto& cam = line.camera;
    cam[1].offline = true;
    line.start();
    CHECK(until([&] { return cam[1].opens > 1; }));
    CHECK(!line.runner.triggerReady(0));
    cam[1].offline = false;
    line.ready();
    cam[2].delay_ms = -1;
    line.shoot();
    CHECK(until([&] { return cam[2].shots == 1; }));
    cam[2].offline = true;
    auto reply = line.next();
    CHECK(reply.part == -1 && reply.missing.empty() && reply.id == 1);
    cam[0].send(999, 0);
    CHECK(until([&] {
        std::lock_guard<std::mutex> lock(cam[0].mutex);
        return cam[0].queue.empty();
    }));
    cam[1].offline = true;
    CHECK(until([&] { return line.lost == 2; }));
    cam[2].delay_ms = 0;
    cam[1].offline = false;
    cam[2].offline = false;
    line.ready();
    line.shoot();
    CHECK(line.next().part == 2);
    CHECK(cam[0].opens == 1 && line.runner.totalStats()[0].reconnect_count == 2);
}
void timed() {
    Line line(2, false);
    for (auto& cam : line.cfg.cameras) cam.software_trigger_interval_ms = 60;
    line.cfg.grab_timeout_ms = 20;
    line.camera[1].delay_ms = -1;
    slow = 120;
    line.start();
    auto r = line.next();
    CHECK(r.id == 0 && r.part == 0 && r.missing == std::vector<std::string>{"cam1"});
    line.camera[1].delay_ms = 0;
    CHECK(line.next().part == 2);
    CHECK(line.runner.totalStats()[0].missed_triggers == 1);
    while (line.next().part < 8) {
    }
    auto a = line.next();
    auto b = line.next();
    CHECK(b.time - a.time >= milliseconds(40));
}
void stops() {
    for (int mode = 0; mode < 5; mode++) {
        Line line(2, mode < 3);
        line.cfg.grab_timeout_ms = 5000;
        if (mode == 0) line.camera[1].offline = true;
        if (mode == 4)
            for (auto& cam : line.cfg.cameras) cam.software_trigger_interval_ms = 5000;
        line.start();
        CHECK(until([&] { return line.camera[0].reads >= 1; }));
        if (mode == 2) {
            line.ready();
            line.camera[1].delay_ms = -1;
            line.shoot();
            CHECK(until([&] { return line.camera[1].shots == 1; }));
        }
        if (mode == 3) line.camera[0].send(1, fake::nowNs());
        if (mode == 4) CHECK(line.next().part == 1);
        std::this_thread::sleep_for(milliseconds(30));
        line.stop();
        if (mode == 2) CHECK(line.next().part == -1);
        if (mode == 3) CHECK(line.runner.totalStats()[0].missed_triggers == 0);
    }
}
}  // namespace

int main(int argc, char**) {
    {
        Line line(2);
        line.camera[1].fail_feature = true;
        auto st = line.init();
        CHECK(!st.ok() && st.message().find("box/cam1") != std::string::npos);
    }
    command(2, 210);
    earliestImageLatency();
    command(8, argc > 1 ? 10000 : 210);
    wired(argc > 1 ? 10000 : 200);
    restartFailure(true);
    restartFailure(false);
    outage();
    timed();
    stops();
    std::cout << "all multi-camera tests passed\n";
}
