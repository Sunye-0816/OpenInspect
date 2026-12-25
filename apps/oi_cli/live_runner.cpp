// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "live_runner.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "camera_grab_utils.h"
#include "oi/camera.h"
#include "oi/flow.h"

namespace oi {
namespace cli {
namespace {

using SteadyClock = std::chrono::steady_clock;

// 分段睡眠的最大单段时长（毫秒），保证停止请求在重连、软件触发和等信号期间快速生效。
constexpr std::int64_t kSleepSliceMs = 20;

// 等信号拍照：一次最多丢这么多帧没人要的旧图。相机不理触发模式、一直出图时也不会丢个没完。
constexpr int kMaxStaleFrames = 256;

// 单个统计桶保留的耗时样本上限：常规运行和长时间测试下完全精确；24x7 连续运行时用蓄水池抽样
// 控住内存（每工位约几 MB），同时用在线累加与最大值保持 mean 和 max 始终精确。
constexpr std::size_t kMaxTimingSamples = 200000;

std::int64_t steadyNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               SteadyClock::now().time_since_epoch())
        .count();
}

// 轻量确定性 PRNG（xorshift64*），用于超过样本上限后的蓄水池抽样。
std::uint64_t nextRand(std::uint64_t* state) {
    std::uint64_t x = *state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * 2685821657736338717ULL;
}

struct TimingBucket {
    std::uint64_t count = 0;
    double sum = 0.0;
    double exact_max = 0.0;
    std::vector<double> samples;
    std::uint64_t rng_state = 0x9e3779b97f4a7c15ULL;

    void add(double v) {
        if (!std::isfinite(v)) return;
        ++count;
        sum += v;
        if (count == 1 || v > exact_max) exact_max = v;
        if (samples.size() < kMaxTimingSamples) {
            samples.push_back(v);
        } else {
            const std::uint64_t slot = nextRand(&rng_state) % count;
            if (slot < kMaxTimingSamples) {
                samples[static_cast<std::size_t>(slot)] = v;
            }
        }
    }

    void reset() {
        count = 0;
        sum = 0.0;
        exact_max = 0.0;
        samples.clear();
    }

    TimingSummary summarize() const {
        if (count == 0) return {};
        TimingSummary out = summarizeTimings(samples);
        out.mean = sum / static_cast<double>(count);
        out.max = exact_max;
        return out;
    }
};

struct StatsBucket {
    std::uint64_t cycles = 0;
    std::uint64_t pass_count = 0;
    std::uint64_t fail_count = 0;
    std::uint64_t none_count = 0;
    std::uint64_t error_count = 0;
    std::uint64_t dropped_frames = 0;
    std::uint64_t reconnect_count = 0;
    std::uint64_t camera_error_count = 0;
    std::uint64_t missed_triggers = 0;
    TimingBucket flow_ms;
    TimingBucket latency_ms;

    void recordCycle(CycleOutcome outcome, double flow_duration_ms, double end_to_end_ms) {
        ++cycles;
        switch (outcome) {
            case CycleOutcome::kPass:
                ++pass_count;
                break;
            case CycleOutcome::kFail:
                ++fail_count;
                break;
            case CycleOutcome::kNone:
                ++none_count;
                break;
            case CycleOutcome::kError:
                ++error_count;
                return;
        }
        flow_ms.add(flow_duration_ms);
        latency_ms.add(end_to_end_ms);
    }

    void reset() { *this = StatsBucket{}; }

    StationStatsSnapshot toSnapshot(const std::string& station_id, double elapsed_sec) const {
        StationStatsSnapshot snap;
        snap.station_id = station_id;
        snap.elapsed_sec = elapsed_sec > 0.0 ? elapsed_sec : 0.0;
        snap.cycles = cycles;
        snap.pass_count = pass_count;
        snap.fail_count = fail_count;
        snap.none_count = none_count;
        snap.error_count = error_count;
        snap.dropped_frames = dropped_frames;
        snap.reconnect_count = reconnect_count;
        snap.camera_error_count = camera_error_count;
        snap.missed_triggers = missed_triggers;
        snap.timing_count = flow_ms.count;
        snap.flow_ms = flow_ms.summarize();
        snap.latency_ms = latency_ms.summarize();
        if (snap.elapsed_sec > 0.0) {
            snap.rate_per_sec = static_cast<double>(cycles) / snap.elapsed_sec;
        }
        return snap;
    }
};

// 开始采集之前设好相机：先按顺序设工位文件里的参数，等信号拍照的再设成软件触发。
Status prepareCamera(ICamera& camera, const std::string& station_id, const StationCamera& cam_cfg) {
    bool user_set_selector = false;
    for (const auto& feat : cam_cfg.features) {
        const Status st = camera.setFeature(feat.name, feat.value);
        if (!st.ok()) {
            return {st.code(), "station '" + station_id + "': setFeature(" + feat.name + "=" +
                                   feat.value + "): " + st.message()};
        }
        if (feat.name == "TriggerSelector") user_set_selector = true;
    }
    if (cam_cfg.trigger == CameraTrigger::kCommand) {
        const Status st = configureSoftwareTrigger(camera, user_set_selector, false, false);
        if (!st.ok()) {
            return {st.code(), "station '" + station_id +
                                   "': cannot set the camera to software trigger: " + st.message()};
        }
    }
    return Status::Ok();
}

// 丢掉已经到了的帧。返回错误时相机断开了。
Status dropArrivedFrames(ICamera& camera) {
    Frame frame;
    for (int i = 0; i < kMaxStaleFrames; ++i) {
        const Status st = camera.grab(0, &frame);
        if (st.code() == StatusCode::kDeadlineExceeded) break;
        if (!st.ok()) return st;
    }
    return Status::Ok();
}

// 叫相机拍一张，等它的图。返回 kDeadlineExceeded：等了 timeout_ms 没有图，或者要停止运行了；
// 别的错误：相机断开了。
Status shootOnce(ICamera& camera, int timeout_ms, const std::atomic<bool>& stop_requested,
                 Frame* out) {
    Status st = dropArrivedFrames(camera);
    if (!st.ok()) return st;
    st = camera.executeCommand("TriggerSoftware");
    if (!st.ok()) return {StatusCode::kUnavailable, "TriggerSoftware failed: " + st.message()};
    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        // 一段一段等，停止运行时不用等满。
        const std::int64_t left_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - SteadyClock::now())
                .count();
        const std::int64_t wait_ms = std::min(kSleepSliceMs, std::max<std::int64_t>(left_ms, 0));
        st = camera.grab(static_cast<int>(wait_ms), out);
        if (st.code() != StatusCode::kDeadlineExceeded) return st;
        if (left_ms <= 0 || stop_requested.load(std::memory_order_acquire)) return st;
    }
}

bool sleepInterruptibleUntil(const std::atomic<bool>& stop_requested,
                             SteadyClock::time_point deadline) {
    while (!stop_requested.load(std::memory_order_acquire)) {
        const auto now = SteadyClock::now();
        if (now >= deadline) return true;
        const auto remaining_us =
            std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
        const std::int64_t slice_us =
            std::min<std::int64_t>(remaining_us > 0 ? remaining_us : 1, kSleepSliceMs * 1000);
        std::this_thread::sleep_for(std::chrono::microseconds(slice_us));
    }
    return false;
}

void closeCamera(std::unique_ptr<ICamera>* camera) {
    if (camera != nullptr && *camera != nullptr) {
        (*camera)->stop();
        camera->reset();
    }
}

// 一次读取流程文件原文并加载，避免加载与记录原文读到不同版本；错误信息与 Flow::fromFile 一致。
Status loadFlowFileWithText(const std::string& utf8_path, const Registry& registry,
                            std::shared_ptr<Flow>* out_flow, std::string* out_text) {
    try {
        const std::filesystem::path path = std::filesystem::u8path(utf8_path);
        std::ifstream file(path, std::ios::binary);
        if (!file) return {StatusCode::kNotFound, "cannot open flow file " + utf8_path};
        std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        std::unique_ptr<Flow> loaded;
        Status st = Flow::fromJson(text, registry, &loaded, path.parent_path().u8string());
        if (!st.ok()) return {st.code(), utf8_path + ": " + st.message()};
        *out_flow = std::move(loaded);
        *out_text = std::move(text);
        return Status::Ok();
    } catch (const std::exception& e) {
        return {StatusCode::kInternal, utf8_path + ": " + e.what()};
    }
}

// 核对新旧流程的输入端口名字和类型集合完全一致（不依赖声明顺序）。
bool flowInputsMatch(const std::vector<PortDef>& a, const std::vector<PortDef>& b) {
    if (a.size() != b.size()) return false;
    for (const PortDef& pa : a) {
        bool found = false;
        for (const PortDef& pb : b) {
            if (pa.name == pb.name) {
                if (pa.type != pb.type) return false;
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    return true;
}

}  // namespace

Status checkStationInputs(const StationConfig& station, const std::vector<PortDef>& flow_inputs) {
    if (flow_inputs.size() != station.cameras.size()) {
        return {StatusCode::kInvalidArgument,
                "station '" + station.id + "': flow has " + std::to_string(flow_inputs.size()) +
                    " input(s), but station defines " + std::to_string(station.cameras.size()) +
                    " camera(s)"};
    }
    for (const StationCamera& cam_cfg : station.cameras) {
        const PortDef* matched_input = nullptr;
        for (const auto& port : flow_inputs) {
            if (port.name == cam_cfg.input) {
                matched_input = &port;
                break;
            }
        }
        if (matched_input == nullptr) {
            return {StatusCode::kInvalidArgument,
                    "station '" + station.id + "': camera input '" + cam_cfg.input +
                        "' does not match flow input '" + flow_inputs[0].name + "'"};
        }
        if (matched_input->type != "Image") {
            return {StatusCode::kInvalidArgument, "station '" + station.id + "': flow input '" +
                                                      matched_input->name + "' has type '" +
                                                      matched_input->type + "', expected 'Image'"};
        }
    }
    return Status::Ok();
}

Verdict overallVerdict(const Context& ctx, const std::vector<std::string>& output_keys) {
    Verdict verdict = Verdict::kUnknown;
    for (const auto& key : output_keys) {
        const Value* value = ctx.find(key);
        if (value == nullptr) continue;
        if (const auto* ms = std::get_if<std::vector<Measurement>>(value)) {
            for (const auto& m : *ms) {
                if (m.verdict == Verdict::kFail) verdict = Verdict::kFail;
                if (m.verdict == Verdict::kPass && verdict == Verdict::kUnknown) {
                    verdict = Verdict::kPass;
                }
            }
        }
    }
    return verdict;
}

CycleOutcome verdictOutcome(Verdict verdict) {
    if (verdict == Verdict::kPass) return CycleOutcome::kPass;
    if (verdict == Verdict::kFail) return CycleOutcome::kFail;
    return CycleOutcome::kNone;
}

struct LiveRunner::StationRuntime {
    StationConfig config;
    std::string input_key;
    // 流程及其原文：工位线程在每件开始前短暂拿锁取走 shared_ptr 副本并登记 in_use，
    // 跑完流程立刻在锁内清掉，运行期间不持锁，保证高帧率下 swapFlow 也能及时排上。
    mutable std::mutex flow_mutex;
    std::condition_variable flow_changed;
    std::shared_ptr<Flow> flow;
    std::string flow_text;
    const Flow* in_use = nullptr;
    std::uint64_t flow_version = 1;
    std::uint64_t in_use_version = 0;
    std::uint64_t started_seq = 0;
    std::unique_ptr<ICameraDriver> driver;
    std::unique_ptr<ICamera> camera;  // init() 时可能已打开，也可能为 nullptr 等待重试
    std::thread worker;

    // 等信号拍照：一次最多一个信号，从收下到做完都是 kBusy。
    enum class Slot {
        kOffline,  // 相机没连上，或者工位没在跑
        kReady,
        kBusy,
    };
    struct Signal {
        std::uint64_t id = 0;
        std::int64_t time_ns = 0;  // 收到信号的时间
    };
    mutable std::mutex signal_mutex;  // 保护 slot、signal
    std::condition_variable signal_arrived;
    Slot slot = Slot::kOffline;
    std::optional<Signal> signal;  // 收下了、工位线程还没取走的
    bool ready_sent = false;       // 上次报的是不是 kReady，只在工位线程里用

    void setSlot(Slot next) {
        std::lock_guard<std::mutex> lock(signal_mutex);
        slot = next;
    }
    // 等一小会儿，有信号就取走。
    std::optional<Signal> waitSignal() {
        std::unique_lock<std::mutex> lock(signal_mutex);
        signal_arrived.wait_for(lock, std::chrono::milliseconds(kSleepSliceMs),
                                [this] { return signal.has_value(); });
        return std::exchange(signal, std::nullopt);
    }

    mutable std::mutex stats_mutex;
    std::atomic<std::int64_t> finished_time_ns{0};
    std::int64_t interval_start_ns = 0;
    StatsBucket interval;
    StatsBucket total;
};

LiveRunner::LiveRunner() = default;

LiveRunner::~LiveRunner() {
    requestStop();
    wait();
    // 若 init() 成功但从未调用 start()，析构时显式停机并关闭所有已打开的相机。
    for (auto& rt : stations_) {
        closeCamera(&rt->camera);
    }
}

Status LiveRunner::init(const StationFile& station_file, const Registry& registry,
                        LiveCallbacks callbacks, LiveRunOptions options) {
    if (initialized_ || started_) {
        return {StatusCode::kFailedPrecondition, "LiveRunner is already initialized"};
    }
    if (station_file.stations.empty()) {
        return {StatusCode::kInvalidArgument, "station file must contain at least one station"};
    }

    std::vector<std::unique_ptr<StationRuntime>> built;
    built.reserve(station_file.stations.size());
    std::vector<CameraEvent> waiting_events;

    auto cleanupAndFail = [&built](Status st) -> Status {
        for (auto& rt : built) {
            closeCamera(&rt->camera);
        }
        built.clear();
        return st;
    };

    std::set<std::string> seen_station_ids;
    for (const auto& cfg : station_file.stations) {
        if (cfg.id.empty()) {
            return cleanupAndFail({StatusCode::kInvalidArgument, "station id must not be empty"});
        }
        if (!seen_station_ids.insert(cfg.id).second) {
            return cleanupAndFail(
                {StatusCode::kInvalidArgument, "duplicate station id '" + cfg.id + "'"});
        }
        if (cfg.cameras.size() != 1) {
            return cleanupAndFail(
                {StatusCode::kInvalidArgument,
                 "station '" + cfg.id + "': this build cannot run several cameras in one station"});
        }
        if (cfg.grab_timeout_ms <= 0) {
            return cleanupAndFail({StatusCode::kInvalidArgument,
                                   "station '" + cfg.id + "': grab_timeout_ms must be positive"});
        }
        if (cfg.reconnect_interval_ms <= 0) {
            return cleanupAndFail(
                {StatusCode::kInvalidArgument,
                 "station '" + cfg.id + "': reconnect_interval_ms must be positive"});
        }
        const StationCamera& cam_cfg = cfg.cameras[0];
        if (cam_cfg.trigger == CameraTrigger::kCommand && options.trigger_ids == nullptr) {
            return cleanupAndFail(
                {StatusCode::kInvalidArgument,
                 "station '" + cfg.id +
                     "': the camera waits for photo signals (\"trigger\": \"command\"), which only "
                     "oi_station can receive"});
        }
        if (cam_cfg.software_trigger_interval_ms < 0) {
            return cleanupAndFail(
                {StatusCode::kInvalidArgument,
                 "station '" + cfg.id + "': software_trigger_interval_ms must be non-negative"});
        }

        auto rt = std::make_unique<StationRuntime>();
        rt->config = cfg;

        // 1. 每个工位独立加载一份流程并留存原文，校验流程输入与相机一对一匹配且类型为 Image。
        Status st = loadFlowFileWithText(cfg.flow_path, registry, &rt->flow, &rt->flow_text);
        if (!st.ok()) {
            return cleanupAndFail(
                {st.code(), "station '" + cfg.id + "': load flow failed: " + st.message()});
        }

        st = checkStationInputs(cfg, rt->flow->inputs());
        if (!st.ok()) return cleanupAndFail(st);
        rt->input_key = "input." + cam_cfg.input;

        // 2. 每个工位各自创建一个相机驱动实例，避免重连时跨线程共用同一个驱动实例。
        st = registry.createCameraDriver(cam_cfg.driver, &rt->driver);
        if (!st.ok()) {
            return cleanupAndFail({st.code(), "station '" + cfg.id + "': create camera driver '" +
                                                  cam_cfg.driver + "' failed: " + st.message()});
        }

        // 3. 打开相机并按顺序设置参数：open() 失败不退出，交给工位线程重试；setFeature()
        // 失败报错退出。
        st = rt->driver->open(cam_cfg.open, &rt->camera);
        if (!st.ok()) {
            rt->camera.reset();
            waiting_events.push_back(
                {cfg.id, CameraEventKind::kWaiting, /*is_reconnect=*/false, st.message()});
        } else {
            st = prepareCamera(*rt->camera, cfg.id, cam_cfg);
            if (!st.ok()) {
                closeCamera(&rt->camera);
                return cleanupAndFail(st);
            }
        }

        built.push_back(std::move(rt));
    }

    callbacks_ = std::move(callbacks);
    options_ = options;
    stations_ = std::move(built);
    initialized_ = true;

    for (const auto& ev : waiting_events) {
        emitCameraEvent(ev);
    }
    return Status::Ok();
}

Status LiveRunner::start() {
    if (!initialized_) {
        return {StatusCode::kFailedPrecondition, "LiveRunner is not initialized"};
    }
    if (started_) {
        return {StatusCode::kFailedPrecondition, "LiveRunner is already started"};
    }

    // 不重置 stop_requested_：保留 init() 与 start() 之间收到的停止请求，让工位线程立刻退出。
    start_time_ns_ = steadyNowNs();
    active_stations_.store(stations_.size(), std::memory_order_release);

    for (auto& rt : stations_) {
        rt->finished_time_ns.store(0, std::memory_order_release);
        std::lock_guard<std::mutex> lock(rt->stats_mutex);
        rt->interval_start_ns = start_time_ns_;
        rt->interval.reset();
        rt->total.reset();
    }

    started_ = true;
    for (auto& rt : stations_) {
        StationRuntime* raw = rt.get();
        rt->worker = std::thread([this, raw]() { runStation(*raw); });
    }
    return Status::Ok();
}

void LiveRunner::requestStop() noexcept { stop_requested_.store(true, std::memory_order_release); }

bool LiveRunner::stopRequested() const noexcept {
    return stop_requested_.load(std::memory_order_acquire);
}

TriggerReply LiveRunner::trigger(const std::string& station_id, std::uint64_t* trigger_id) {
    const std::int64_t now_ns = steadyNowNs();
    const auto it = std::find_if(stations_.begin(), stations_.end(), [&station_id](const auto& rt) {
        return rt->config.id == station_id;
    });
    if (it == stations_.end()) return TriggerReply::kNoStation;
    StationRuntime& rt = **it;
    if (rt.config.cameras[0].trigger != CameraTrigger::kCommand) return TriggerReply::kNotCommand;

    TriggerReply reply = TriggerReply::kAccepted;
    {
        std::lock_guard<std::mutex> lock(rt.signal_mutex);
        if (rt.slot == StationRuntime::Slot::kOffline || stopRequested()) {
            reply = TriggerReply::kNotReady;
        } else if (rt.slot == StationRuntime::Slot::kBusy) {
            reply = TriggerReply::kBusy;
        } else {
            *trigger_id = options_.trigger_ids->fetch_add(1) + 1;
            rt.slot = StationRuntime::Slot::kBusy;
            rt.signal = StationRuntime::Signal{*trigger_id, now_ns};
        }
    }
    if (reply == TriggerReply::kAccepted) {
        rt.signal_arrived.notify_one();
    } else {
        std::lock_guard<std::mutex> lock(rt.stats_mutex);
        ++rt.interval.missed_triggers;
        ++rt.total.missed_triggers;
    }
    return reply;
}

bool LiveRunner::triggerReady(std::size_t index) const {
    const StationRuntime& rt = *stations_.at(index);
    std::lock_guard<std::mutex> lock(rt.signal_mutex);
    return rt.slot == StationRuntime::Slot::kReady && !stopRequested();
}

bool LiveRunner::allFinished() const noexcept {
    return started_ && active_stations_.load(std::memory_order_acquire) == 0;
}

void LiveRunner::wait() {
    for (auto& rt : stations_) {
        if (rt->worker.joinable()) {
            rt->worker.join();
        }
    }
}

std::vector<StationStatsSnapshot> LiveRunner::takeIntervalStats() {
    const std::int64_t now_ns = steadyNowNs();

    std::vector<StationStatsSnapshot> out;
    out.reserve(stations_.size());
    for (auto& rt : stations_) {
        StatsBucket local;
        std::int64_t begin_ns = 0;
        std::int64_t end_ns = 0;
        {
            std::lock_guard<std::mutex> lock(rt->stats_mutex);
            const std::int64_t st_finished = rt->finished_time_ns.load(std::memory_order_acquire);
            end_ns = st_finished > 0 ? st_finished : now_ns;
            begin_ns = rt->interval_start_ns > 0 ? rt->interval_start_ns : start_time_ns_;
            std::swap(local, rt->interval);
            if (end_ns > rt->interval_start_ns) {
                rt->interval_start_ns = end_ns;
            }
        }
        const double elapsed_sec =
            end_ns > begin_ns ? static_cast<double>(end_ns - begin_ns) / 1e9 : 0.0;
        out.push_back(local.toSnapshot(rt->config.id, elapsed_sec));
    }
    return out;
}

std::vector<StationStatsSnapshot> LiveRunner::totalStats() const {
    const std::int64_t now_ns = steadyNowNs();

    std::vector<StationStatsSnapshot> out;
    out.reserve(stations_.size());
    for (const auto& rt : stations_) {
        StatsBucket local;
        std::int64_t end_ns = 0;
        {
            std::lock_guard<std::mutex> lock(rt->stats_mutex);
            const std::int64_t st_finished = rt->finished_time_ns.load(std::memory_order_acquire);
            end_ns = st_finished > 0 ? st_finished : now_ns;
            local = rt->total;
        }
        const double elapsed_sec = (started_ && end_ns > start_time_ns_)
                                       ? static_cast<double>(end_ns - start_time_ns_) / 1e9
                                       : 0.0;
        out.push_back(local.toSnapshot(rt->config.id, elapsed_sec));
    }
    return out;
}

std::size_t LiveRunner::stationCount() const noexcept { return stations_.size(); }

const StationConfig& LiveRunner::stationConfig(std::size_t index) const {
    return stations_.at(index)->config;
}

Status LiveRunner::swapFlow(std::size_t index, std::shared_ptr<Flow> next, std::string text,
                            std::uint64_t* from_seq, std::shared_ptr<Flow>* previous) {
    if (!initialized_) {
        return {StatusCode::kFailedPrecondition, "LiveRunner is not initialized"};
    }
    if (index >= stations_.size()) {
        return {StatusCode::kInvalidArgument, "station index out of range"};
    }
    if (!next) {
        return {StatusCode::kInvalidArgument, "next flow must not be null"};
    }

    StationRuntime& rt = *stations_[index];
    std::shared_ptr<Flow> old_flow;
    std::uint64_t next_seq = 0;
    {
        std::unique_lock<std::mutex> lock(rt.flow_mutex);
        if (!flowInputsMatch(rt.flow->inputs(), next->inputs())) {
            return {
                StatusCode::kInvalidArgument,
                "station '" + rt.config.id + "': new flow inputs do not match the current flow"};
        }
        old_flow = std::move(rt.flow);
        const std::uint64_t old_version = rt.flow_version;
        rt.flow = std::move(next);
        rt.flow_text = std::move(text);
        ++rt.flow_version;
        next_seq = rt.started_seq + 1;
        rt.flow_changed.wait(
            lock, [&] { return rt.in_use_version != old_version && rt.in_use != old_flow.get(); });
    }
    if (from_seq != nullptr) *from_seq = next_seq;
    if (previous != nullptr) *previous = std::move(old_flow);
    return Status::Ok();
}

std::shared_ptr<const Flow> LiveRunner::flow(std::size_t index) const {
    const StationRuntime& rt = *stations_.at(index);
    std::lock_guard<std::mutex> lock(rt.flow_mutex);
    return rt.flow;
}

std::string LiveRunner::flowText(std::size_t index) const {
    const StationRuntime& rt = *stations_.at(index);
    std::lock_guard<std::mutex> lock(rt.flow_mutex);
    return rt.flow_text;
}

bool LiveRunner::sleepInterruptibleMs(std::int64_t duration_ms) const {
    if (duration_ms <= 0) return !stopRequested();
    return sleepInterruptibleUntil(stop_requested_,
                                   SteadyClock::now() + std::chrono::milliseconds(duration_ms));
}

void LiveRunner::emitCameraEvent(const CameraEvent& event) const {
    if (callbacks_.on_camera_event) {
        callbacks_.on_camera_event(event);
    }
}

void LiveRunner::setReady(StationRuntime& rt, bool ready) {
    if (rt.ready_sent == ready) return;
    rt.ready_sent = ready;
    if (!callbacks_.on_trigger_event) return;
    TriggerEvent event;
    event.station_id = rt.config.id;
    event.kind = ready ? TriggerEventKind::kReady : TriggerEventKind::kNotReady;
    callbacks_.on_trigger_event(event);
}

void LiveRunner::missSignal(StationRuntime& rt, std::uint64_t trigger_id, TriggerMiss miss) {
    {
        std::lock_guard<std::mutex> lock(rt.stats_mutex);
        ++rt.interval.missed_triggers;
        ++rt.total.missed_triggers;
    }
    if (!callbacks_.on_trigger_event) return;
    TriggerEvent event;
    event.station_id = rt.config.id;
    event.kind = TriggerEventKind::kMissed;
    event.trigger_id = trigger_id;
    event.miss = miss;
    callbacks_.on_trigger_event(event);
}

void LiveRunner::runStation(StationRuntime& rt) {
    struct FinishGuard {
        LiveRunner* self;
        StationRuntime* runtime;
        ~FinishGuard() {
            runtime->finished_time_ns.store(steadyNowNs(), std::memory_order_release);
            closeCamera(&runtime->camera);
            self->active_stations_.fetch_sub(1, std::memory_order_acq_rel);
        }
    } finish_guard{this, &rt};

    const StationConfig& cfg = rt.config;
    const StationCamera& cam_cfg = cfg.cameras[0];
    const bool use_sw_trigger = cam_cfg.software_trigger_interval_ms > 0;
    const auto sw_interval = std::chrono::milliseconds(cam_cfg.software_trigger_interval_ms);
    const bool on_command = cam_cfg.trigger == CameraTrigger::kCommand;
    std::optional<StationRuntime::Signal> signal;  // 正在做的信号

    bool ever_connected = false;
    bool camera_started = false;
    bool has_prev_frame_id = false;
    bool awaiting_trigger_frame = false;
    std::uint64_t prev_frame_id = 0;
    std::uint64_t seq = 0;

    auto reachedMaxCycles = [&]() -> bool {
        return options_.max_cycles > 0 && seq >= options_.max_cycles;
    };

    // 不再收信号，收下了还没做完的都答复“没拍成”。
    auto stopSignals = [&]() {
        if (!on_command) return;
        std::optional<StationRuntime::Signal> waiting;
        {
            std::lock_guard<std::mutex> lock(rt.signal_mutex);
            rt.slot = StationRuntime::Slot::kOffline;
            waiting = std::exchange(rt.signal, std::nullopt);
        }
        setReady(rt, false);
        for (auto* s : {&signal, &waiting}) {
            if (*s) missSignal(rt, (*s)->id, TriggerMiss::kNotReady);
            s->reset();
        }
    };
    auto startSignals = [&]() {
        if (!on_command) return;
        rt.setSlot(StationRuntime::Slot::kReady);
        setReady(rt, true);
    };

    auto disconnectCamera = [&](const std::string& reason) {
        stopSignals();
        closeCamera(&rt.camera);
        camera_started = false;
        has_prev_frame_id = false;
        prev_frame_id = 0;
        awaiting_trigger_frame = false;
        emitCameraEvent({cfg.id, CameraEventKind::kDisconnected, /*is_reconnect=*/false, reason});
    };

    auto recordReconnectError = [&](std::unique_ptr<ICamera>* cam, const std::string& reason) {
        closeCamera(cam);
        {
            std::lock_guard<std::mutex> lock(rt.stats_mutex);
            ++rt.interval.camera_error_count;
            ++rt.total.camera_error_count;
        }
        emitCameraEvent({cfg.id, CameraEventKind::kReconnectError, ever_connected, reason});
    };

    // init() 里已经打开并设好参数的相机，直接启动采集；启动失败则关掉转入重连循环。
    if (rt.camera != nullptr && !stopRequested() && !reachedMaxCycles()) {
        const Status start_st = rt.camera->start();
        if (start_st.ok()) {
            camera_started = true;
            ever_connected = true;
            emitCameraEvent({cfg.id, CameraEventKind::kConnected, /*is_reconnect=*/false, ""});
            startSignals();
        } else {
            disconnectCamera(start_st.message());
        }
    }

    SteadyClock::time_point next_trigger = SteadyClock::now();

    Context ctx;
    FlowRunReport report;
    Frame frame;

    while (!stopRequested() && !reachedMaxCycles()) {
        // 1. 相机未打开时按 reconnect_interval_ms 周期重试 open() -> setFeature() -> start()。
        if (rt.camera == nullptr || !camera_started) {
            if (!sleepInterruptibleMs(cfg.reconnect_interval_ms)) break;
            if (reachedMaxCycles()) break;

            std::unique_ptr<ICamera> cam;
            Status st = rt.driver->open(cam_cfg.open, &cam);
            if (!st.ok() || cam == nullptr) continue;

            st = prepareCamera(*cam, cfg.id, cam_cfg);
            if (!st.ok()) {
                recordReconnectError(&cam, st.message());
                continue;
            }

            st = cam->start();
            if (!st.ok()) {
                recordReconnectError(&cam,
                                     "station '" + cfg.id + "': start failed: " + st.message());
                continue;
            }

            rt.camera = std::move(cam);
            camera_started = true;
            has_prev_frame_id = false;
            prev_frame_id = 0;
            next_trigger = SteadyClock::now();
            awaiting_trigger_frame = false;

            const bool is_reconnect = ever_connected;
            ever_connected = true;
            if (is_reconnect) {
                std::lock_guard<std::mutex> lock(rt.stats_mutex);
                ++rt.interval.reconnect_count;
                ++rt.total.reconnect_count;
            }
            emitCameraEvent({cfg.id, CameraEventKind::kConnected, is_reconnect, ""});
            startSignals();
        }

        // 2. 软件触发调度：到点发 TriggerSoftware，落后不补发、下次定在“现在 + 间隔”；
        //    等待下一触发点时分段睡，让停止请求立即生效。
        int grab_wait_ms = cfg.grab_timeout_ms;
        if (use_sw_trigger) {
            if (!awaiting_trigger_frame && SteadyClock::now() < next_trigger) {
                if (!sleepInterruptibleUntil(stop_requested_, next_trigger)) break;
                if (stopRequested() || reachedMaxCycles()) break;
            }

            if (SteadyClock::now() >= next_trigger) {
                const Status trig_st = rt.camera->executeCommand("TriggerSoftware");
                if (!trig_st.ok()) {
                    disconnectCamera("TriggerSoftware failed: " + trig_st.message());
                    continue;
                }
                next_trigger = SteadyClock::now() + sw_interval;
                awaiting_trigger_frame = true;
            }

            const auto rem_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                    next_trigger - SteadyClock::now())
                                    .count();
            const std::int64_t rem_ms = rem_us > 0 ? (rem_us + 999) / 1000 : 1;
            grab_wait_ms = static_cast<int>(
                std::min<std::int64_t>(cfg.grab_timeout_ms, std::max<std::int64_t>(1, rem_ms)));
        }

        // 3. 取图：kDeadlineExceeded 不算错，其它错误关相机转入重连。
        if (on_command) {
            signal = rt.waitSignal();
            if (!signal) {
                // 没有信号时来的帧不检测；也从这里发现相机断开了。
                const Status idle_st = dropArrivedFrames(*rt.camera);
                if (!idle_st.ok()) disconnectCamera(idle_st.message());
                continue;
            }
            setReady(rt, false);
            const Status shot_st =
                shootOnce(*rt.camera, cfg.grab_timeout_ms, stop_requested_, &frame);
            if (shot_st.code() == StatusCode::kDeadlineExceeded) {
                if (stopRequested()) break;
                // 没收到图。重新开始采集：迟到的图不能算到下一个信号上。
                const std::uint64_t missed_id = signal->id;
                signal.reset();
                rt.camera->stop();
                const Status restart_st = rt.camera->start();
                // 先能收信号再答复：收到答复马上重拍不会被拒绝。
                if (restart_st.ok()) rt.setSlot(StationRuntime::Slot::kReady);
                missSignal(rt, missed_id, TriggerMiss::kNoImage);
                if (restart_st.ok()) {
                    setReady(rt, true);
                } else {
                    disconnectCamera("restart after a missing image failed: " +
                                     restart_st.message());
                }
                continue;
            }
            if (!shot_st.ok()) {
                disconnectCamera(shot_st.message());
                continue;
            }
            if (callbacks_.on_trigger_event) {
                TriggerEvent captured;
                captured.station_id = cfg.id;
                captured.kind = TriggerEventKind::kCaptured;
                captured.trigger_id = signal->id;
                callbacks_.on_trigger_event(captured);
            }
        } else {
            const Status grab_st = rt.camera->grab(grab_wait_ms, &frame);
            if (grab_st.code() == StatusCode::kDeadlineExceeded) continue;
            if (!grab_st.ok()) {
                disconnectCamera(grab_st.message());
                continue;
            }
        }
        awaiting_trigger_frame = false;

        // 4. 统计丢帧。等信号拍照时每个信号都有自己的答复，不看帧号。
        std::uint64_t dropped = 0;
        if (has_prev_frame_id && !on_command) {
            dropped = countDroppedFrames(prev_frame_id, frame.frame_id);
        }
        has_prev_frame_id = true;
        prev_frame_id = frame.frame_id;

        std::string part_id;
        if (options_.take_part_id) {
            part_id =
                options_.take_part_id(cfg.id, signal ? signal->time_ns : frame.image.timestamp_ns);
        }

        // 5. 运行流程与总判定。
        std::shared_ptr<Flow> current;
        {
            std::lock_guard<std::mutex> lock(rt.flow_mutex);
            current = rt.flow;
            rt.in_use = current.get();
            rt.in_use_version = rt.flow_version;
            rt.started_seq = seq + 1;
        }
        // 每条离开本段的路径都在锁内放掉 current 并清掉 in_use，再唤醒等待中的 swapFlow，
        // 确保旧流程不会在工位线程里析构，也不必等 on_cycle 回调完成。
        struct FlowUseGuard {
            StationRuntime* runtime;
            std::shared_ptr<Flow>* flow_ref;
            ~FlowUseGuard() {
                {
                    std::lock_guard<std::mutex> lock(runtime->flow_mutex);
                    flow_ref->reset();
                    runtime->in_use = nullptr;
                    runtime->in_use_version = 0;
                }
                runtime->flow_changed.notify_all();
            }
        };

        double latency_ms = 0.0;
        CycleOutcome outcome = CycleOutcome::kError;
        StatusCode error_code = StatusCode::kOk;
        std::string error_msg;
        std::vector<std::pair<std::string, Value>> outputs;
        {
            FlowUseGuard flow_guard{&rt, &current};

            ctx.clear();
            ctx.set(rt.input_key, frame.image);
            report.nodes.clear();
            report.total_ms = 0.0;
            const Status flow_st = current->run(ctx, &report);

            const std::int64_t done_ns = steadyNowNs();
            latency_ms = report.total_ms;
            if (frame.image.timestamp_ns > 0) {
                latency_ms = done_ns >= frame.image.timestamp_ns
                                 ? static_cast<double>(done_ns - frame.image.timestamp_ns) / 1e6
                                 : 0.0;
            }

            if (flow_st.ok()) {
                outcome = verdictOutcome(overallVerdict(ctx, current->outputs()));
            } else {
                outcome = CycleOutcome::kError;
                error_code = flow_st.code();
                error_msg = flow_st.message();
            }
            const std::string& part_id_from = current->partIdFrom();
            if (part_id.empty() && !part_id_from.empty() && options_.part_id_from_text) {
                if (const auto* text = ctx.get<std::string>(part_id_from)) {
                    part_id = options_.part_id_from_text(*text);
                }
            }
            // 要的话先把流程输出取出来（图像只多一份引用，不拷贝像素）。
            if (options_.collect_outputs && callbacks_.on_cycle) {
                for (const auto& key : current->outputs()) {
                    if (const Value* value = ctx.find(key)) outputs.emplace_back(key, *value);
                }
            }
            // 立刻清空 Context，释放对当前帧 Image 缓冲区的额外引用计数，避免占住驱动图像池。
            ctx.clear();

            ++seq;
        }

        {
            std::lock_guard<std::mutex> lock(rt.stats_mutex);
            rt.interval.dropped_frames += dropped;
            rt.total.dropped_frames += dropped;
            rt.interval.recordCycle(outcome, report.total_ms, latency_ms);
            rt.total.recordCycle(outcome, report.total_ms, latency_ms);
        }

        const std::uint64_t trigger_id = signal ? signal->id : 0;
        signal.reset();
        // 先能收下一个信号再交出结果：收到结果马上给信号不会被拒绝。
        if (on_command) rt.setSlot(StationRuntime::Slot::kReady);

        if (callbacks_.on_cycle) {
            CycleResult result;
            result.station_id = cfg.id;
            result.seq = seq;
            result.frame_id = frame.frame_id;
            result.part_id = std::move(part_id);
            result.trigger_id = trigger_id;
            result.outcome = outcome;
            result.error_code = error_code;
            result.error_message = std::move(error_msg);
            result.flow_ms = report.total_ms;
            result.latency_ms = latency_ms;
            result.image = std::move(frame.image);
            result.outputs = std::move(outputs);
            callbacks_.on_cycle(result);
        } else {
            frame.image = Image{};
        }
        if (on_command) setReady(rt, true);
    }
    stopSignals();
}

}  // namespace cli
}  // namespace oi
