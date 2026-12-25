// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检测服务的运行（docs/api/service-api.md 3.6、3.8）：开始、停止、状态和统计，每个工位留着的最近几帧。
// 工位的运行、重连、软件触发、总判定和存图都用 oi_cli live 的 LiveRunner、LiveImageSaver，
// 规则和 oi_cli live 一样。
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "api_json.h"
#include "live_runner.h"
#include "live_saver.h"
#include "oi/registry.h"
#include "oi/status.h"
#include "oi/types.h"
#include "part_ids.h"
#include "recorder.h"

namespace oi {
namespace station {

// 整个运行的状态（3.6 的 state）。
enum class RunState { kStopped, kStarting, kRunning, kStopping };

// "stopped"、"starting"、"running"、"stopping"。
const char* runStateName(RunState state);

// 工位留着的一帧（3.8）。
struct KeptFrame {
    std::uint64_t seq = 0;                       // 这个工位从 1 开始的检测序号
    std::uint64_t frame_id = 0;                  // 相机帧号，0 表示相机不提供
    std::chrono::system_clock::time_point time;  // 流程跑完的时间
    Image image;  // 和相机给的帧共享缓冲区，不拷贝像素
    std::string input{};  // 默认主相机的输入名，按名称取图时改成选中的相机
    std::vector<cli::CycleImage> images{};  // 仅多相机工位保存，按配置顺序排列
};

enum class FrameLookup {
    kFound,
    kNoStation,  // 正在运行（或上次运行）的工位里没有这个 ID
    kGone,       // 这一帧已经不在了
};

// 运行中发生的事，交给 WebSocket 推送（第 4 节）。回调里不能等，也不能回头调 RunManager
// （onRunState 是拿着 RunManager 的锁调用的，好让收到的顺序和状态变化的顺序一致），只能放进队列。
class RunListener {
public:
    virtual ~RunListener() = default;
    // 运行状态变了。by 是开始或停止运行的人，空表示服务自己；error 只在开始失败（回到 stopped）时
    // 不为空。
    virtual void onRunState(RunState state, const std::string& by, const Status* error,
                            std::chrono::system_clock::time_point time) = 0;
    // 一件检测完了，在工位线程里调用。result 的图像和输出和工位共享缓冲区。
    virtual void onCycle(const cli::CycleResult& result,
                         std::chrono::system_clock::time_point time) = 0;
    // 相机事件，在工位线程或开始运行的线程里调用。station_state 是事件以后工位的状态（3.6）。
    virtual void onCamera(const cli::CameraEvent& event, const std::string& station_state,
                          std::chrono::system_clock::time_point time) = 0;
    // 等信号拍照的工位上发生的事（3.27）。当场被拒绝的信号也在这里报：kMissed，trigger_id 为 0，在给
    // 信号的线程里调用；其余在工位线程里调用。
    virtual void onTrigger(const cli::TriggerEvent& /*event*/,
                           std::chrono::system_clock::time_point /*time*/) {}
};

// "waiting"、"connected"、"disconnected"、"reconnect_error"（4.3 的 camera 消息）。
const char* cameraEventName(cli::CameraEventKind kind);

// "not_running"、"not_ready"、"busy"、"no_image"（4.3 的 trigger_missed 消息）。
const char* triggerMissName(cli::TriggerMiss miss);

// "pass"、"fail"、"none"、"error"（4.3 的 cycle 消息）。
const char* cycleOutcomeName(cli::CycleOutcome outcome);

Json cycleError(StatusCode code, const std::string& message);

// WebSocket 和记录库共用的单件摘要。
Json cycleImages(const std::vector<cli::CycleImage>& images);
Json cycleFields(const cli::CycleResult& r, std::chrono::system_clock::time_point time);

struct RunManagerOptions {
    std::string data_dir;
    RecordOptions records;
    // 工位文件（UTF-8 路径）。每次开始都重新读。
    std::string station_file;
    // 每个工位留着最近几帧，0 表示不留。留着的帧占着内存；驱动零拷贝交出缓冲区时也占着驱动的
    // 缓冲区，相机的 buffer_count 要比它大。
    std::size_t keep_frames = 4;
    // 存图（工位文件的 save_images）写文件的函数，在存图线程里调用。空表示这个版本不能存图：
    // 工位文件里有要存图的工位时，开始运行失败。
    cli::LiveImageSaver::WriteFn write_image;
    // 收运行中发生的事，可以为空。要比 RunManager 活得久。有它时每件都带上流程输出。
    RunListener* listener = nullptr;
    // 算子现在是哪个版本，运行时会换的（Python 算子）才有，别的返回空的。可以为空。
    std::function<std::string(const std::string& op)> operator_revision;
    std::function<std::chrono::system_clock::time_point()> clock;  // 空时用系统时钟
};

// 开始、停止和查询可以从任意线程同时调用。
class RunManager {
public:
    // registry 要比 RunManager 活得久（流程里的算子可能拿着它）。
    RunManager(const Registry& registry, RunManagerOptions options);
    ~RunManager();  // 等正在进行的开始做完，再停止运行

    RunManager(const RunManager&) = delete;
    RunManager& operator=(const RunManager&) = delete;

    // 开始运行（3.6）：重新读工位文件，为每个工位加载流程、创建驱动、打开相机、设参数，做完才返回，
    // 带模型的流程可能要几秒到几十秒。相机打不开不算失败，那个工位等它上线。by 是开始运行的人，
    // 空表示服务自己（启动后自动开始）。
    // - 不是 stopped 时返回 kFailedPrecondition，*conflict 为 true（HTTP 的 409 running）。
    // - 工位文件、流程、设参数出错时返回那个错误，记进 last_error，状态回到 stopped，上次运行的
    //   统计和留着的帧不变。
    Status start(const std::string& by, bool* conflict);

    // 停止运行（3.6）：请求所有工位停止，等它们停下、存图队列写完再返回。by 是停止运行的人，
    // 空表示服务自己。
    // - 已经停了返回 Ok；正在停止时等它停完再返回 Ok；这两种 *stopped_here 为 false。
    // - 正在开始时返回 kFailedPrecondition（HTTP 的 409 starting）。
    Status stop(const std::string& by, bool* stopped_here);

    // 工位下一件的工件编号（3.15）。开始运行时清空。
    PartIds& partIds() { return part_ids_; }

    // 给一个工位一次拍照信号（3.27），不等拍完。收下时 *trigger_id 是它的编号，结果从 listener 的
    // onCycle 或者 onTrigger（kMissed）来。
    cli::TriggerReply trigger(const std::string& station, std::uint64_t* trigger_id);

    RunState state() const;
    bool recordsAvailable() const { return store_.available(); }

    // GET /api/v1/run 的正文（3.6）。
    Json toJson() const;

    // WebSocket stats 消息的 stations（4.3）：[{"id", "state", "interval", "total"}]。
    // interval 是上次调用到现在的统计，取了就清零，所以只给一个调用方用（每秒一次）。
    // stations 为 nullptr 时只清零 interval，不算全程统计。不在运行时返回 false。
    bool takeStats(Json* stations);

    // 正在运行（或上次运行）的工位 ID，按工位文件里的顺序；还没运行过时为空。
    std::vector<std::string> stationIds() const;

    // 一个工位留着的帧，从新到旧（3.8）。工位不在正在运行（或上次运行）的工位里时返回 false。
    bool listFrames(const std::string& station, std::vector<KeptFrame>* out) const;

    // 按检测序号找一帧。
    FrameLookup findFrame(const std::string& station, std::uint64_t seq, KeptFrame* out) const;

    // 3.30 运行中改参数：两步换流程（中间由调用方备份并写盘）。
    // 1. snapshotFlow() 短暂拿锁取得当前运行态与使用该流程文件的工位快照；
    // 2. prepareFlowSwap() 拿着 runner 的 shared_ptr 在锁外（调用方的 plugin_mutex 内）为每个
    //    工位加载新流程（传入正在跑的流程作为 previous）并核对输入；
    // 3. 写完文件后调用 applyFlowSwap() 逐个 swapFlow 并更新 flow_revision；过程中若已停机，
    //    跳过已停工位、不写入 applied。换下的旧流程和未换上的流程都交回调用方在 plugin_mutex
    //    内释放。
    struct AppliedStation {
        std::string station;
        std::uint64_t from_seq = 0;
    };

    struct FlowSwapSnapshot {
        struct Target {
            std::size_t index = 0;
            std::string station_id;
            std::string flow_revision;
            // 开始运行时 operator_revision() 给的：算子名 → 版本。
            std::map<std::string, std::string> operator_revisions;
        };

        RunState state = RunState::kStopped;
        bool station_path_changed = false;  // 请求工位在当前运行中对应的是另一份流程文件
        std::vector<Target> targets;
        // 内部引用，由 RunManager 使用；清空时须在 plugin_mutex 内进行。
        std::shared_ptr<void> session_ref;
        std::shared_ptr<cli::LiveRunner> runner;
    };

    struct PreparedFlowSwap {
        struct Target {
            std::size_t index = 0;
            std::string station_id;
            std::shared_ptr<Flow> next;
        };

        std::string text;
        std::string new_revision;
        std::vector<Target> targets;
        std::shared_ptr<void> session_ref;
        std::shared_ptr<cli::LiveRunner> runner;
    };

    FlowSwapSnapshot snapshotFlow(const std::string& flow_display_path,
                                  const std::string& requested_station) const;

    Status prepareFlowSwap(const FlowSwapSnapshot& snapshot, const std::string& new_text,
                           const std::string& new_revision, const std::string& base_dir,
                           PreparedFlowSwap* out, std::string* reason) const;

    void applyFlowSwap(PreparedFlowSwap* prepared, std::vector<AppliedStation>* applied,
                       std::vector<std::shared_ptr<Flow>>* discarded_flows);

    // 正在运行的工位，从开始运行起一直在用算子 op 的不是 revision 这个版本，按工位文件里的顺序。
    std::vector<std::string> stationsNotRunning(const std::string& op,
                                                const std::string& revision) const;

private:
    struct Session;
    struct LastError {
        std::string code;
        std::string message;
        std::string time;
    };

    std::chrono::system_clock::time_point now() const;
    Status startSession(Session* session, const std::string& by);
    void onCycle(Session* session, cli::LiveImageSaver* saver, const cli::CycleResult& result);
    void notifyState(RunState state, const std::string& by, const Status* error) const;
    std::shared_ptr<const Session> currentSession() const;
    Json idleStationsJson() const;

    const Registry& registry_;
    const RunManagerOptions options_;
    RecordStore store_;
    PartIds part_ids_;
    std::atomic<std::uint64_t> trigger_ids_{0};  // 最后一个收下的拍照信号的编号

    mutable std::mutex mutex_;
    std::condition_variable state_changed_;
    RunState state_ = RunState::kStopped;
    // 正在运行（或上次运行）的那一次；开始成功时换成新的，还没成功开始过时为空。
    std::shared_ptr<Session> session_;
    std::optional<LastError> last_error_;
};

// 一个工位的统计（3.6 的 total，也是 WebSocket stats 消息的 interval、total）：字段名同
// StationStatsSnapshot，再加上存图和记录线程各自的成功、丢弃计数。
Json stationStatsJson(const cli::StationStatsSnapshot& stats, const cli::SaveCounts& saves,
                      const cli::SaveCounts& records = {});

}  // namespace station
}  // namespace oi
