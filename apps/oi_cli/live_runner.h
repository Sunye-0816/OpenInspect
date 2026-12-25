// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli live 的连续运行引擎（工位线程、相机重连、软件触发、等信号拍照、总判定与统计）。
// 只依赖核心（oi::core）、oi_cli_camera_utils 和 oi_cli_bench_stats，不依赖 OpenCV / Aravis，
// 单独编成静态库 oi_cli_live 供命令行与单元测试直接链接。
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "bench_stats.h"
#include "oi/context.h"
#include "oi/flow.h"
#include "oi/operator.h"
#include "oi/registry.h"
#include "oi/station.h"
#include "oi/status.h"
#include "oi/types.h"

namespace oi {
namespace cli {

// 按 oi_cli 约定计算一次流程运行的总判定：
// 流程输出里的 Measurement 只要有一项为 FAIL 即返回 kFail；否则有 PASS 返回 kPass；都没有返回
// kUnknown。
Verdict overallVerdict(const Context& ctx, const std::vector<std::string>& output_keys);

// 工位的相机和流程输入一一对应：个数一样，每台相机的 input 是流程的一个输入，类型是 Image。
// 对不上时返回 kInvalidArgument，信息带工位 ID。oi_station 替换流程前也用它检查。
Status checkStationInputs(const StationConfig& station, const std::vector<PortDef>& flow_inputs);

using OutputInputTable = std::shared_ptr<const std::map<std::string, std::string>>;

// 一件内某台相机的原图。offset_ms 从本件最早到达的一张算起，图像共享底层缓冲区。
struct CycleImage {
    std::string input;
    std::uint64_t frame_id;
    double offset_ms;
    Image image;
};

// 单件检测的最终结果分类（与统计项 PASS / FAIL / 无判定 / 出错 一一对应）。
enum class CycleOutcome {
    kPass,
    kFail,
    kNone,   // 流程成功且总判定为 kUnknown（无 PASS / FAIL 测量）
    kError,  // 流程 run() 返回错误
};

CycleOutcome verdictOutcome(Verdict verdict);

// 单件检测结果：在工位线程内传给 on_cycle 回调。
struct CycleResult {
    std::string station_id;
    std::uint64_t seq = 0;       // 该工位从 1 开始的检测序号
    std::uint64_t frame_id = 0;  // 相机帧号（0 表示相机不提供）
    // 工件编号（LiveRunOptions 的 take_part_id、part_id_from_text 给的），没有时为空。
    std::string part_id;
    // 是哪个拍照信号拍的（LiveRunner::trigger）；不是等信号拍照的工位为 0。
    std::uint64_t trigger_id = 0;
    CycleOutcome outcome = CycleOutcome::kNone;
    // outcome == kError 时流程返回的错误码。
    StatusCode error_code = StatusCode::kOk;
    std::string error_message;  // outcome == kError 时的错误原因
    double flow_ms = 0.0;       // FlowRunReport::total_ms（毫秒）
    double latency_ms = 0.0;  // 流程完成时 steady_clock - frame.image.timestamp_ns（毫秒）；
                              // 相机未提供时间戳（timestamp_ns <= 0）时等于 flow_ms
    Image image;  // 共享底层缓冲区，不拷贝像素数据
    // 流程输出（Flow::outputs() 的键和值，按流程里的顺序）。只有 LiveRunOptions::collect_outputs
    // 为 true 时才填；图像等大块数据共享缓冲区，不拷贝像素。流程出错时只有出错前已经写出的那些。
    std::vector<std::pair<std::string, Value>> outputs;
    // 只有多相机工位填写，按配置顺序排列，首项与主图共享缓冲区。
    std::vector<CycleImage> images{};
    OutputInputTable output_inputs{};
};

// 接线多相机工位的窗口、成功件最大时间差及同相机最短帧间隔，未测到的项为空。
struct PairingStats {
    int window_ms;
    std::optional<double> max_offset_ms, min_interval_ms;
};

// 相机连接状态变化与相机级错误事件。
enum class CameraEventKind {
    kWaiting,    // 启动时 open() 失败，等待相机上线并由工位线程按间隔重试
    kConnected,  // 相机已连接并完成参数设置与 start()
    kDisconnected,  // 运行中 grab() / TriggerSoftware / start() 失败，已关闭相机准备重连
    kReconnectError,  // 重连时 setFeature() 或 start() 失败，已关闭相机等下一次重试
};

struct CameraEvent {
    std::string station_id;
    CameraEventKind kind = CameraEventKind::kWaiting;
    bool is_reconnect = false;  // kConnected 时为 false 表示首次连接，true 表示断线后重连
    std::string message;        // 失败或断开原因（kConnected 时为空）
    std::string input{};        // 多相机工位的相机名，单相机留空
};

// 一次拍照信号收没收下（LiveRunner::trigger）。
enum class TriggerReply {
    kAccepted,
    kNoStation,   // 没有这个工位
    kNotCommand,  // 这个工位不是等信号拍照的（StationCamera::trigger）
    kNotRunning,  // 没在运行（LiveRunner 自己不用，给 oi_station）
    kNotReady,    // 相机没连上，或者正在停止
    kBusy,        // 上一件还没做完。不排队：等到能拍时，工件可能已经走了
};

// 信号没拍成的原因。
enum class TriggerMiss {
    kNotRunning,  // 没在运行（LiveRunner 自己不用，给 oi_station）
    kNotReady,    // 相机没连上，或者收下以后相机断开、停止运行了
    kBusy,        // 上一件还没做完
    kNoImage,     // 拍了，但是等了 grab_timeout_ms 没收到图
};

// 等信号拍照的工位上发生的事。
enum class TriggerEventKind {
    kReady,     // 能收信号了
    kNotReady,  // 不能收了：收下了一个信号，或者相机断开、工位停了
    kCaptured,  // 图收到了，工件可以动了；接着跑流程，做完以后是 on_cycle
    kMissed,    // 收下的信号没拍成，不会有 on_cycle
};

struct TriggerEvent {
    std::string station_id;
    TriggerEventKind kind = TriggerEventKind::kNotReady;
    std::uint64_t trigger_id = 0;               // kCaptured、kMissed 时是哪个信号
    TriggerMiss miss = TriggerMiss::kNotReady;  // kMissed 时
    // 仅多相机工位的 kMissed、kNoImage 事件列出缺图的相机，按配置顺序排列。
    std::vector<std::string> missing{};
    bool multi = false;  // 拒绝信号时也要区分单相机和多相机工位
};

// 单个工位在一段区间或全程内的统计快照（存图张数与丢弃张数由存图线程单独计）。
struct StationStatsSnapshot {
    std::string station_id;
    double elapsed_sec = 0.0;
    std::uint64_t cycles = 0;  // 检测总次数（= pass + fail + none + error）
    std::uint64_t pass_count = 0;
    std::uint64_t fail_count = 0;
    std::uint64_t none_count = 0;
    std::uint64_t error_count = 0;  // 流程 run() 出错次数
    std::uint64_t dropped_frames = 0;
    std::uint64_t reconnect_count = 0;     // 断线重连次数（启动后首次连上不算）
    std::uint64_t camera_error_count = 0;  // 重连时 setFeature() / start() 失败次数
    std::uint64_t missed_triggers = 0;     // 没拍成的信号数，当场被拒绝的也算
    std::uint64_t timing_count = 0;        // 参与耗时统计的成功次数
    TimingSummary flow_ms;                 // 流程耗时（mean / p50 / p95 / max，毫秒）
    TimingSummary latency_ms;              // 端到端延迟（mean / p50 / p95 / max，毫秒）
    double rate_per_sec = 0.0;             // 检测速率（cycles / elapsed_sec）
    bool multi = false;  // 多相机工位为真，统计行要显示没拍成的件数
};

struct LiveCallbacks {
    // 每件检测完成时在工位线程内调用；多工位时会并发调用，调用方需保证自身线程安全。
    // 回调不得抛异常（工位线程未捕获回调异常）。
    std::function<void(const CycleResult&)> on_cycle;
    // 相机等待、连接、断开或重连设参失败时调用（kWaiting 可能在 init()
    // 主线程调用，其余在工位线程调用）。回调不得抛异常。
    std::function<void(const CameraEvent&)> on_camera_event;
    // 等信号拍照的工位上发生的事，在工位线程里调用。当场被拒绝的信号不在这里报，看 trigger() 的
    // 返回。回调不得抛异常。
    std::function<void(const TriggerEvent&)> on_trigger_event = nullptr;
    // 多相机的缺图和窗口提醒。各工位线程可并发调用，回调须线程安全且不能抛异常。
    std::function<void(const std::string&)> on_pairing_log = nullptr;
};

struct LiveRunOptions {
    // 每个工位检测满 max_cycles 次后自动停止该工位线程；0 表示不限次数（直到 requestStop）。
    std::uint64_t max_cycles = 0;
    // 把流程输出放进 CycleResult::outputs（检测服务 oi_station 要推给界面）。oi_cli live 不用，
    // 省掉每件一次的拷贝。
    bool collect_outputs = false;
    // 取到一帧以后、跑流程之前在工位线程里调用，返回这一件的工件编号（没有时为空字符串）。
    // time_ns 是 Image::timestamp_ns（相机不给时间时不大于 0）；等信号拍照时是收到信号的时间。
    // 不得抛异常。可以为空。
    std::function<std::string(const std::string& station_id, std::int64_t time_ns)> take_part_id =
        nullptr;
    // take_part_id 没给编号、流程写了 part_id_from 时，跑完流程以后在工位线程里调用：把读到的文字
    // 变成工件编号，不合要求时返回空字符串。流程出错、但出错前已经读到文字时也调用。不得抛异常。
    // 可以为空。
    std::function<std::string(const std::string& text)> part_id_from_text = nullptr;
    // 拍照信号的编号从这里取（先加一再用），要比 LiveRunner 活得久。为空表示没有地方收信号：
    // 有等信号拍照的工位时 init() 失败。
    std::atomic<std::uint64_t>* trigger_ids = nullptr;
    std::map<std::string, OutputInputTable> output_inputs{};
};

// 连续运行引擎：负责工位启动准备、每工位独立线程取图与跑流程、自动重连、软件触发和统计汇总。
// 析构时会自动请求停止并等待全部工位线程退出。
class LiveRunner {
public:
    LiveRunner();
    ~LiveRunner();

    LiveRunner(const LiveRunner&) = delete;
    LiveRunner& operator=(const LiveRunner&) = delete;

    // 启动准备（在主线程调用）：
    // - 调用方必须保证 registry 的生命周期长于 LiveRunner（流程内算子可能通过 HostServices 持有
    //   registry 指针）；
    // - 为每个工位独立加载流程，校验流程输入与相机一对一匹配且类型为 Image；
    // - 为每台相机独立创建驱动实例；
    // - 打开相机并按顺序 setFeature()：open() 失败不退出（发 kWaiting，交工位线程按间隔重试）；
    //   setFeature() 失败报错返回，错误信息带工位 ID、参数名和值；
    // - 任何失败都会关闭此前已经打开的相机。
    Status init(const StationFile& station_file, const Registry& registry,
                LiveCallbacks callbacks = {}, LiveRunOptions options = {});

    // 为每个工位启动一个线程开始连续运行；未 init() 或已启动时返回 kFailedPrecondition。
    Status start();

    // 请求全部工位停止。任意线程可安全调用，只写原子量（无锁）。
    void requestStop() noexcept;

    bool stopRequested() const noexcept;

    // 给一个工位一次拍照信号，可以从任意线程调用。收下时马上返回，*trigger_id 是它的编号；它最后
    // 一定有一个结果：on_cycle，或者 kMissed 事件（可能在这个函数返回之前就来了）。
    TriggerReply trigger(const std::string& station_id, std::uint64_t* trigger_id);

    // 等信号拍照的工位现在能不能收信号；别的工位总是 false。
    bool triggerReady(std::size_t index) const;
    // init 后可从任意线程读快照。非接线多相机或下标越界时返回空。
    std::optional<PairingStats> pairing(std::size_t index) const;

    // 全部工位线程是否均已退出（--cycles 模式下主线程可据此及时结束等待）。
    bool allFinished() const noexcept;

    // 阻塞等待全部工位线程结束并确保相机已 stop() 与关闭；可安全重复调用。
    void wait();

    // 取出并清零各工位“上次取到现在”的区间统计（线程安全，按工位顺序返回）。
    std::vector<StationStatsSnapshot> takeIntervalStats();

    // 读取各工位从 start() 至今的全程统计（线程安全，按工位顺序返回）。
    // 已经结束的工位只算到它自己退出的时刻。
    std::vector<StationStatsSnapshot> totalStats() const;

    std::size_t stationCount() const noexcept;
    const StationConfig& stationConfig(std::size_t index) const;

    // 把一个工位的流程换成 next。正在做的那一件用旧的做完，之后都用新的；等它做完才返回。
    // *from_seq 是从第几件起用新的，*previous 是换下来的旧流程，由调用方放掉。
    // 线程约定：同一时间只允许一个外部线程调用 swapFlow（服务里由 edit_mutex 保证），
    // 工位线程只读。未 init() 返回 kFailedPrecondition；index 越界、next 为空或新流程输入
    // 与当前流程不一致时返回 kInvalidArgument 且不替换。
    Status swapFlow(std::size_t index, std::shared_ptr<Flow> next, std::string text,
                    std::uint64_t* from_seq, std::shared_ptr<Flow>* previous);

    // 正在跑的流程，给 Flow::fromJson 的 previous 用；和它的原文。
    // 同一时间由单一换流程线程或只读线程安全调用。
    std::shared_ptr<const Flow> flow(std::size_t index) const;
    std::string flowText(std::size_t index) const;

private:
    struct StationRuntime;

    void runStation(StationRuntime& rt);
    void emitCameraEvent(const CameraEvent& event) const;
    // 下面几个只在工位线程里调用，等信号拍照的工位用。
    void setReady(StationRuntime& rt, bool ready);
    void missSignal(StationRuntime& rt, std::uint64_t trigger_id, TriggerMiss miss,
                    std::vector<std::string> missing = {});

    LiveCallbacks callbacks_;
    LiveRunOptions options_;
    bool initialized_ = false;
    bool started_ = false;
    std::atomic<bool> stop_requested_{false};
    std::atomic<std::size_t> active_stations_{0};
    std::int64_t start_time_ns_ = 0;
    std::vector<std::unique_ptr<StationRuntime>> stations_;
};

}  // namespace cli
}  // namespace oi
