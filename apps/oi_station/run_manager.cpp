// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "run_manager.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <iostream>
#include <map>
#include <utility>
#include <variant>

#include "config_files.h"
#include "oi/select_backend.h"
#include "oi/station.h"
#include "output_input.h"
#include "output_json.h"
#include "station_log.h"
#include "time_text.h"

namespace oi {
namespace station {
namespace {

// JSON 没有 NaN 和无穷大。
Json number(double v) { return std::isfinite(v) ? Json(v) : Json(nullptr); }

Json timingJson(const cli::TimingSummary& t) {
    Json j;
    j["mean"] = number(t.mean);
    j["p50"] = number(t.p50);
    j["p95"] = number(t.p95);
    j["max"] = number(t.max);
    return j;
}

// 工位的 state（3.6）由相机事件得出。
const char* stationStateFor(cli::CameraEventKind kind) {
    switch (kind) {
        case cli::CameraEventKind::kWaiting:
            return "waiting_camera";
        case cli::CameraEventKind::kConnected:
            return "running";
        case cli::CameraEventKind::kDisconnected:
        case cli::CameraEventKind::kReconnectError:
            break;
    }
    return "reconnecting";
}

Json stationJson(const std::string& id, const std::string& state, const std::string& camera_message,
                 const std::string& next_part_id, bool on_command, const std::string& flow_revision,
                 const Json& total) {
    Json j;
    j["id"] = id;
    j["state"] = state;
    j["camera_message"] = camera_message;
    j["next_part_id"] = next_part_id.empty() ? Json(nullptr) : Json(next_part_id);
    j["trigger"] = on_command ? "command" : "camera";
    j["trigger_ready"] = on_command ? Json(false) : Json(nullptr);
    j["backends"] = Json::array();
    j["flow_revision"] = flow_revision.empty() ? Json(nullptr) : Json(flow_revision);
    j["total"] = total;
    return j;
}

bool waitsForCommand(const StationConfig& cfg) {
    return !cfg.cameras.empty() && cfg.cameras[0].trigger == CameraTrigger::kCommand;
}

// 流程里用深度学习模型的节点各用哪个推理后端：参数里有 backend 的算子按 backend、device 选，和
// 它们自己加载时的选法一样（oi/select_backend.h）。流程刚加载成功，读不出来时当作没有。
Json usedBackends(const Registry& registry, const std::string& flow_path) {
    Json backends = Json::array();
    ConfigText text;
    if (!readConfigText(flow_path, &text).ok()) return backends;
    const Json flow = Json::parse(text.bytes, nullptr, false);
    if (!flow.is_object() || !flow.contains("nodes")) return backends;
    const std::vector<OperatorInfo> ops = registry.list();
    for (const auto& node : flow["nodes"]) {
        if (!node.is_object() || !node.contains("id") || !node.contains("op")) continue;
        const auto op = std::find_if(ops.begin(), ops.end(), [&node](const OperatorInfo& info) {
            return node["op"] == info.name;
        });
        if (op == ops.end()) continue;
        const Json params = node.value("params", Json::object());
        const auto text_param = [&](const char* name, std::string* value) {
            for (const ParamDef& p : op->params) {
                const auto* fallback = std::get_if<std::string>(&p.default_value);
                if (p.name != name || fallback == nullptr) continue;
                *value = params.value(name, *fallback);
                return true;
            }
            return false;
        };
        std::string backend, device;
        if (!text_param("backend", &backend) || !text_param("device", &device)) continue;
        std::unique_ptr<IInferenceBackend> selected;
        if (!selectBackend(registry, backend, device, &selected).ok()) continue;
        backends.push_back({{"node", node["id"]}, {"backend", selected->info().name}});
    }
    return backends;
}

// 流程里的算子现在是哪个版本，没有版本的不列。
std::map<std::string, std::string> operatorRevisions(
    const std::string& flow_text,
    const std::function<std::string(const std::string& op)>& revision_of) {
    std::map<std::string, std::string> revisions;
    const Json flow = Json::parse(flow_text, nullptr, false);
    if (!revision_of || !flow.is_object()) return revisions;
    for (const Json& node : flow.value("nodes", Json::array())) {
        const std::string op = node.value("op", "");
        const std::string revision = revision_of(op);
        if (!revision.empty()) revisions[op] = revision;
    }
    return revisions;
}

}  // namespace

const char* runStateName(RunState state) {
    switch (state) {
        case RunState::kStopped:
            return "stopped";
        case RunState::kStarting:
            return "starting";
        case RunState::kRunning:
            return "running";
        case RunState::kStopping:
            return "stopping";
    }
    return "stopped";
}

const char* cameraEventName(cli::CameraEventKind kind) {
    switch (kind) {
        case cli::CameraEventKind::kWaiting:
            return "waiting";
        case cli::CameraEventKind::kConnected:
            return "connected";
        case cli::CameraEventKind::kDisconnected:
            return "disconnected";
        case cli::CameraEventKind::kReconnectError:
            return "reconnect_error";
    }
    return "disconnected";
}

const char* triggerMissName(cli::TriggerMiss miss) {
    switch (miss) {
        case cli::TriggerMiss::kNotRunning:
            return "not_running";
        case cli::TriggerMiss::kNotReady:
            return "not_ready";
        case cli::TriggerMiss::kBusy:
            return "busy";
        case cli::TriggerMiss::kNoImage:
            return "no_image";
    }
    return "not_ready";
}

const char* cycleOutcomeName(cli::CycleOutcome outcome) {
    switch (outcome) {
        case cli::CycleOutcome::kPass:
            return "pass";
        case cli::CycleOutcome::kFail:
            return "fail";
        case cli::CycleOutcome::kNone:
            return "none";
        case cli::CycleOutcome::kError:
            return "error";
    }
    return "error";
}

Json cycleError(StatusCode code, const std::string& message) {
    return Json{{"code", statusCodeName(code)}, {"message", message}};
}

Json cycleImages(const std::vector<cli::CycleImage>& images) {
    Json j = Json::array();
    for (auto& img : images) {
        auto item = imageSizeJson(img.image);
        item["input"] = img.input;
        item["frame_id"] = img.frame_id;
        item["offset_ms"] = number(img.offset_ms);
        j.push_back(std::move(item));
    }
    return j;
}

Json cycleFields(const cli::CycleResult& r, std::chrono::system_clock::time_point time) {
    Json j;
    j["time"] = formatLocalTime(time);
    j["station"] = r.station_id;
    j["seq"] = r.seq;
    j["frame_id"] = r.frame_id;
    if (!r.images.empty()) j["images"] = cycleImages(r.images);
    j["part_id"] = r.part_id.empty() ? Json(nullptr) : Json(r.part_id);
    j["outcome"] = cycleOutcomeName(r.outcome);
    j["error"] = nullptr;
    if (r.outcome == cli::CycleOutcome::kError) {
        j["error"] = cycleError(r.error_code, r.error_message);
    }
    j["flow_ms"] = number(r.flow_ms);
    j["latency_ms"] = number(r.latency_ms);
    return j;
}

Json stationStatsJson(const cli::StationStatsSnapshot& stats, const cli::SaveCounts& saves,
                      const cli::SaveCounts& records) {
    Json j;
    j["elapsed_sec"] = number(stats.elapsed_sec);
    j["cycles"] = stats.cycles;
    j["pass_count"] = stats.pass_count;
    j["fail_count"] = stats.fail_count;
    j["none_count"] = stats.none_count;
    j["error_count"] = stats.error_count;
    j["dropped_frames"] = stats.dropped_frames;
    j["reconnect_count"] = stats.reconnect_count;
    j["camera_error_count"] = stats.camera_error_count;
    j["missed_triggers"] = stats.missed_triggers;
    j["timing_count"] = stats.timing_count;
    j["flow_ms"] = timingJson(stats.flow_ms);
    j["latency_ms"] = timingJson(stats.latency_ms);
    j["rate_per_sec"] = number(stats.rate_per_sec);
    j["saved_images"] = saves.saved;
    j["save_dropped"] = saves.dropped;
    j["recorded"] = records.saved;
    j["record_dropped"] = records.dropped;
    return j;
}

// 一次运行（一次成功的开始到下一次开始）。工位线程的回调拿着它的裸指针：工位线程都在停止运行时
// 退出，RunManager 只在停止以后才换掉或析构它。
struct RunManager::Session {
    struct Station {
        std::string id;
        std::string primary;
        std::string flow_path;    // displayPath() 后的流程文件路径，建好以后只读
        bool on_command = false;  // 等信号拍照，建好以后只读
        std::string state = "stopped";
        struct Camera {
            std::string input, state, message;
        };
        std::vector<Camera> cameras;
        std::optional<cli::PairingStats> pairing;
        // 按工位文件顺序建立多相机状态，单相机只记主输入。
        void configure(const StationConfig& cfg) {
            primary = cfg.cameras.front().input;
            if (cfg.cameras.size() < 2) return;
            for (auto& cam : cfg.cameras) cameras.push_back({cam.input, "stopped", ""});
            if (!waitsForCommand(cfg) && cfg.cameras.front().software_trigger_interval_ms == 0)
                pairing = cli::PairingStats{cfg.pair_window_ms, {}, {}};
        }
        // 相机事件只改对应输入，再汇总工位状态。
        void cameraEvent(const cli::CameraEvent& event) {
            has_camera_event = true;
            state = stationStateFor(event.kind);
            camera_message = event.message;
            if (cameras.empty()) return;
            for (auto& cam : cameras)
                if (cam.input == event.input) {
                    cam.state = state;
                    cam.message = event.message;
                }
            aggregate();
        }
        // 按最差状态汇总，原因按配置顺序取第一台离线的相机。
        void aggregate() {
            state = "running";
            camera_message.clear();
            for (auto& cam : cameras) {
                if (cam.state == "running" || cam.state == "stopped") continue;
                if (camera_message.empty()) camera_message = cam.input + ": " + cam.message;
                if (state != "reconnecting") state = cam.state;
            }
        }
        // 仅多相机工位返回相机列表和接线配对统计。
        void fields(Json& row, const std::optional<cli::PairingStats>& stats) const {
            if (cameras.empty()) return;
            for (auto& c : cameras)
                row["cameras"].push_back(
                    {{"input", c.input}, {"state", c.state}, {"message", c.message}});
            row["pairing"] = nullptr;
            if (stats) {
                row["pairing"] = {
                    {"window_ms", stats->window_ms},
                    {"max_offset_ms",
                     stats->max_offset_ms ? Json(*stats->max_offset_ms) : Json(nullptr)},
                    {"min_interval_ms",
                     stats->min_interval_ms ? Json(*stats->min_interval_ms) : Json(nullptr)}};
            }
        }
        bool has_camera_event = false;  // 收到过相机事件
        std::string camera_message;
        Json backends = Json::array();  // 只在运行中有
        std::string flow_revision;  // 正在跑的流程原文的版本号，没在运行时为空
        std::map<std::string, std::string> operator_revisions;  // 同上，见 operator_revision
        std::deque<KeptFrame> frames;                           // 旧的在前
    };

    std::string started_at;
    std::string started_by;                    // 空表示服务自己开始的
    std::map<std::string, std::size_t> index;  // 工位 ID → 下标，建好以后只读

    mutable std::mutex mutex;  // 保护下面这些
    std::vector<Station> stations;
    // 停止以后的全程统计。
    bool finished = false;
    std::vector<cli::StationStatsSnapshot> final_stats;
    std::vector<cli::SaveCounts> final_saves;
    std::unique_ptr<Recorder> recorder;
    // 运行中有，停止以后放掉（释放流程和模型占的内存）。读统计的线程先复制一份 shared_ptr，
    // 不会碰到已经析构的对象。
    std::shared_ptr<cli::LiveImageSaver> saver;
    std::shared_ptr<cli::LiveRunner> runner;

    Station* find(const std::string& id) {
        const auto it = index.find(id);
        return it == index.end() ? nullptr : &stations[it->second];
    }
    const Station* find(const std::string& id) const {
        const auto it = index.find(id);
        return it == index.end() ? nullptr : &stations[it->second];
    }
};

RunManager::RunManager(const Registry& registry, RunManagerOptions options)
    : registry_(registry), options_(std::move(options)) {
    store_.ensureOpen(options_.data_dir);
}

RunManager::~RunManager() {
    {
        // 开始做到一半时不能析构：等它做完。
        std::unique_lock<std::mutex> lock(mutex_);
        state_changed_.wait(lock, [this] { return state_ != RunState::kStarting; });
    }
    bool stopped_here = false;
    stop("", &stopped_here);
}

std::chrono::system_clock::time_point RunManager::now() const {
    return options_.clock ? options_.clock() : std::chrono::system_clock::now();
}

Status RunManager::start(const std::string& by, bool* conflict) {
    *conflict = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != RunState::kStopped) {
            *conflict = true;
            return Status(StatusCode::kFailedPrecondition,
                          std::string("the run is ") + runStateName(state_) + ", stop it first");
        }
        state_ = RunState::kStarting;
        // 停线前留下的编号不能配给新的第一件；从这时起写进来的留着。
        part_ids_.clear();
        notifyState(RunState::kStarting, by, nullptr);
    }
    state_changed_.notify_all();

    auto session = std::make_shared<Session>();
    const Status st = startSession(session.get(), by);
    std::shared_ptr<Session> previous;  // 在锁外析构：放掉上次留着的帧
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (st.ok()) {
            previous = std::move(session_);
            session_ = session;
            last_error_.reset();
            state_ = RunState::kRunning;
        } else {
            last_error_ =
                LastError{statusCodeName(st.code()), st.message(), formatLocalTime(now())};
            state_ = RunState::kStopped;
        }
        notifyState(state_, by, st.ok() ? nullptr : &st);
    }
    state_changed_.notify_all();
    return st;
}

// 拿着 mutex_ 调用：几个线程同时开始、停止时，收到的状态和状态变化的顺序一致。
void RunManager::notifyState(RunState state, const std::string& by, const Status* error) const {
    if (options_.listener != nullptr) options_.listener->onRunState(state, by, error, now());
}

Status RunManager::startSession(Session* session, const std::string& by) {
    StationFile station_file;
    Status st = loadStationFile(options_.station_file, &station_file);
    if (!st.ok()) return st;
    if (!options_.write_image) {
        for (const auto& cfg : station_file.stations) {
            if (cfg.save_when != SaveImagesWhen::kNever) {
                return Status(StatusCode::kFailedPrecondition,
                              "station '" + cfg.id +
                                  "': saving images needs OpenCV; build oi_station with an "
                                  "-opencv or -camera preset");
            }
        }
    }

    session->started_at = formatLocalTime(now());
    session->started_by = by;
    for (std::size_t i = 0; i < station_file.stations.size(); ++i) {
        Session::Station station;
        station.id = station_file.stations[i].id;
        station.flow_path = displayPath(station_file.stations[i].flow_path);
        station.configure(station_file.stations[i]);
        station.on_command = waitsForCommand(station_file.stations[i]);
        session->stations.push_back(std::move(station));
        session->index[station_file.stations[i].id] = i;
    }

    auto saver = std::make_shared<cli::LiveImageSaver>();
    saver->on_file = [session](auto i, auto seq, const cli::SavedPart& files) {
        std::uintmax_t bytes = 0;
        for (auto& file : files) bytes += file.bytes;
        const auto& path = files.front().path;
        cli::CycleResult image;
        image.seq = seq;
        session->recorder->enqueue(i, image, {}, path, bytes, files);
    };
    st = saver->init(station_file, options_.write_image,
                     [](const std::string& station_id, const std::string& message) {
                         logError("[oi_station] [" + station_id + "] save image error: " + message);
                     });
    if (!st.ok()) return st;

    cli::LiveCallbacks callbacks;
    cli::LiveImageSaver* saver_ptr = saver.get();
    callbacks.on_cycle = [this, session, saver_ptr](const cli::CycleResult& result) {
        onCycle(session, saver_ptr, result);
    };
    callbacks.on_pairing_log = [](const std::string& line) { logError("[oi_station] " + line); };
    callbacks.on_camera_event = [this, session](const cli::CameraEvent& event) {
        std::string station_state;
        {
            std::lock_guard<std::mutex> lock(session->mutex);
            Session::Station* station = session->find(event.station_id);
            if (station == nullptr) return;
            station->cameraEvent(event);
            station_state = station->state;
        }
        if (options_.listener != nullptr) options_.listener->onCamera(event, station_state, now());
    };
    callbacks.on_trigger_event = [this](const cli::TriggerEvent& event) {
        if (options_.listener != nullptr) options_.listener->onTrigger(event, now());
    };
    cli::LiveRunOptions run_options;
    run_options.collect_outputs = true;
    for (auto& cfg : station_file.stations)
        if (cfg.cameras.size() > 1) {
            ConfigText text;
            st = readConfigText(cfg.flow_path, &text);
            if (!st.ok()) return st;
            auto flow = Json::parse(text.bytes, nullptr, false);
            run_options.output_inputs[cfg.id] =
                std::make_shared<const OutputInputs>(outputInputs(flow, registry_.list()));
        }
    run_options.take_part_id = [this](const std::string& station_id, std::int64_t time_ns) {
        return part_ids_.take(station_id, time_ns);
    };
    run_options.trigger_ids = &trigger_ids_;
    run_options.part_id_from_text = PartIds::fromText;
    auto runner = std::make_shared<cli::LiveRunner>();
    st = runner->init(station_file, registry_, std::move(callbacks), run_options);
    if (st.ok()) {
        store_.ensureOpen(options_.data_dir);
        session->recorder =
            std::make_unique<Recorder>(store_, station_file, options_.records, options_.clock);
        st = runner->start();
    }
    if (!st.ok()) {
        runner.reset();  // 关掉已经打开的相机
        saver->stop();
        if (session->recorder) session->recorder->stop();
        return st;
    }

    std::vector<Json> backends;
    std::vector<std::string> flow_revisions;
    std::vector<std::map<std::string, std::string>> operator_revisions;
    for (std::size_t i = 0; i < station_file.stations.size(); ++i) {
        backends.push_back(usedBackends(registry_, station_file.stations[i].flow_path));
        flow_revisions.push_back(contentRevision(runner->flowText(i)));
        operator_revisions.push_back(
            operatorRevisions(runner->flowText(i), options_.operator_revision));
    }
    std::lock_guard<std::mutex> lock(session->mutex);
    for (std::size_t i = 0; i < backends.size(); ++i) {
        session->stations[i].backends = std::move(backends[i]);
        session->stations[i].flow_revision = std::move(flow_revisions[i]);
        session->stations[i].operator_revisions = std::move(operator_revisions[i]);
    }
    session->saver = std::move(saver);
    session->runner = std::move(runner);
    // 相机在开始时打开了的工位，工位线程马上会发 connected；在这之前先算作运行中，
    // 开始的返回里不会出现运行中的服务带着 stopped 的工位。已经收到相机事件的按事件来。
    for (auto& station : session->stations) {
        if (!station.has_camera_event) station.state = "running";
        for (auto& cam : station.cameras)
            if (cam.state == "stopped") cam.state = "running";
    }
    return Status::Ok();
}

void RunManager::onCycle(Session* session, cli::LiveImageSaver* saver,
                         const cli::CycleResult& result) {
    const auto it = session->index.find(result.station_id);
    if (it == session->index.end()) return;
    const auto time = now();
    session->recorder->enqueue(it->second, result, time);
    saver->enqueue(it->second, result, time);
    if (options_.keep_frames != 0 && !result.image.empty()) {
        KeptFrame dropped;  // 在锁外放掉最旧的一帧
        std::lock_guard<std::mutex> lock(session->mutex);
        auto& frames = session->stations[it->second].frames;
        frames.push_back({result.seq, result.frame_id, time, result.image,
                          session->stations[it->second].primary, result.images});
        if (frames.size() > options_.keep_frames) {
            dropped = std::move(frames.front());
            frames.pop_front();
        }
    }
    // 先留帧再推：界面收到 cycle 消息以后马上来取这一帧时，它已经在了。
    if (options_.listener != nullptr) options_.listener->onCycle(result, time);
}

Status RunManager::stop(const std::string& by, bool* stopped_here) {
    *stopped_here = false;
    std::shared_ptr<Session> session;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        switch (state_) {
            case RunState::kStopped:
                return Status::Ok();
            case RunState::kStarting:
                return Status(StatusCode::kFailedPrecondition,
                              "the run is starting; stop it after it has started");
            case RunState::kStopping:
                state_changed_.wait(lock, [this] { return state_ != RunState::kStopping; });
                return Status::Ok();
            case RunState::kRunning:
                break;
        }
        state_ = RunState::kStopping;
        session = session_;
        notifyState(RunState::kStopping, by, nullptr);
    }
    state_changed_.notify_all();

    std::shared_ptr<cli::LiveRunner> runner;
    std::shared_ptr<cli::LiveImageSaver> saver;
    {
        std::lock_guard<std::mutex> lock(session->mutex);
        runner = session->runner;
        saver = session->saver;
    }
    runner->requestStop();
    runner->wait();
    saver->stop();  // 写完队列里的图
    session->recorder->stop();
    std::vector<cli::StationStatsSnapshot> stats = runner->totalStats();
    std::vector<cli::SaveCounts> saves = saver->totalCounts();
    {
        std::lock_guard<std::mutex> lock(session->mutex);
        session->final_stats = std::move(stats);
        session->final_saves = std::move(saves);
        session->finished = true;
        for (auto& station : session->stations) {
            station.state = "stopped";
            station.pairing = runner->pairing(session->index.at(station.id));
            for (auto& cam : station.cameras) cam.state = "stopped";
            station.backends = Json::array();
            station.flow_revision.clear();
            station.operator_revisions.clear();
        }
        session->runner.reset();
        session->saver.reset();
    }
    runner.reset();  // 没有别的线程在读统计时，流程和模型在这里释放
    saver.reset();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = RunState::kStopped;
        notifyState(RunState::kStopped, by, nullptr);
    }
    state_changed_.notify_all();
    *stopped_here = true;
    return Status::Ok();
}

cli::TriggerReply RunManager::trigger(const std::string& station, std::uint64_t* trigger_id) {
    bool multi = false;
    std::shared_ptr<cli::LiveRunner> runner;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ == RunState::kRunning) {
            std::lock_guard<std::mutex> session_lock(session_->mutex);
            runner = session_->runner;
            const auto* target = session_->find(station);
            multi = target && !target->cameras.empty();
        }
    }
    cli::TriggerReply reply = cli::TriggerReply::kNoStation;
    if (runner) reply = runner->trigger(station, trigger_id);
    if (reply == cli::TriggerReply::kNoStation) {
        // 没在运行：工位文件里有这个工位才算“没在运行”。
        StationFile file;
        bool known = !loadStationFile(options_.station_file, &file).ok();
        for (auto& cfg : file.stations)
            if (cfg.id == station) {
                known = true;
                multi = cfg.cameras.size() > 1;
                break;
            }
        if (known) reply = cli::TriggerReply::kNotRunning;
    }

    cli::TriggerEvent missed;
    missed.station_id = station;
    missed.multi = multi;
    missed.kind = cli::TriggerEventKind::kMissed;
    switch (reply) {
        case cli::TriggerReply::kAccepted:
        case cli::TriggerReply::kNoStation:
        case cli::TriggerReply::kNotCommand:
            return reply;
        case cli::TriggerReply::kNotRunning:
            missed.miss = cli::TriggerMiss::kNotRunning;
            break;
        case cli::TriggerReply::kNotReady:
            missed.miss = cli::TriggerMiss::kNotReady;
            break;
        case cli::TriggerReply::kBusy:
            missed.miss = cli::TriggerMiss::kBusy;
            break;
    }
    if (options_.listener != nullptr) options_.listener->onTrigger(missed, now());
    return reply;
}

bool RunManager::takeStats(Json* stations) {
    std::shared_ptr<Session> session;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != RunState::kRunning && state_ != RunState::kStopping) return false;
        session = session_;
    }
    std::vector<std::pair<std::string, std::string>> rows;  // 工位 ID、状态
    std::shared_ptr<cli::LiveRunner> runner;
    std::shared_ptr<cli::LiveImageSaver> saver;
    {
        std::lock_guard<std::mutex> lock(session->mutex);
        runner = session->runner;
        saver = session->saver;
        for (const auto& station : session->stations) rows.emplace_back(station.id, station.state);
    }
    if (!runner || !saver) return false;  // 已经停下来了
    const std::vector<cli::StationStatsSnapshot> interval = runner->takeIntervalStats();
    const std::vector<cli::SaveCounts> interval_saves = saver->takeIntervalCounts();
    auto interval_records = session->recorder->counts(true);
    if (stations == nullptr) return true;
    auto total_records = session->recorder->counts(false);
    const std::vector<cli::StationStatsSnapshot> total = runner->totalStats();
    const std::vector<cli::SaveCounts> total_saves = saver->totalCounts();
    const auto statsAt = [](const std::vector<cli::StationStatsSnapshot>& v, std::size_t i) {
        return i < v.size() ? v[i] : cli::StationStatsSnapshot{};
    };
    const auto savesAt = [](const std::vector<cli::SaveCounts>& v, std::size_t i) {
        return i < v.size() ? v[i] : cli::SaveCounts{};
    };
    Json list = Json::array();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        Json j;
        j["id"] = rows[i].first;
        j["state"] = rows[i].second;
        j["interval"] =
            stationStatsJson(statsAt(interval, i), savesAt(interval_saves, i), interval_records[i]);
        j["total"] = stationStatsJson(statsAt(total, i), savesAt(total_saves, i), total_records[i]);
        list.push_back(std::move(j));
    }
    *stations = std::move(list);
    return true;
}

RunState RunManager::state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

std::shared_ptr<const RunManager::Session> RunManager::currentSession() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_;
}

Json RunManager::idleStationsJson() const {
    // 还没运行过：按磁盘上的工位文件列出，统计全为 0；文件读不了或格式不对时为空。
    Json stations = Json::array();
    StationFile station_file;
    if (!loadStationFile(options_.station_file, &station_file).ok()) return stations;
    const Json zero = stationStatsJson(cli::StationStatsSnapshot{}, cli::SaveCounts{});
    for (const auto& cfg : station_file.stations) {
        stations.push_back(stationJson(cfg.id, "stopped", "", part_ids_.next(cfg.id),
                                       waitsForCommand(cfg), "", zero));
        Session::Station station;
        station.configure(cfg);
        station.fields(stations.back(), station.pairing);
    }
    return stations;
}

Json RunManager::toJson() const {
    RunState run_state = RunState::kStopped;
    std::shared_ptr<const Session> session;
    std::optional<LastError> last_error;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        run_state = state_;
        session = session_;
        last_error = last_error_;
    }

    Json j;
    j["state"] = runStateName(run_state);
    j["started_at"] = session ? Json(session->started_at) : Json(nullptr);
    j["started_by"] =
        session && !session->started_by.empty() ? Json(session->started_by) : Json(nullptr);
    if (last_error) {
        Json e;
        e["code"] = last_error->code;
        e["message"] = last_error->message;
        e["time"] = last_error->time;
        j["last_error"] = std::move(e);
    } else {
        j["last_error"] = nullptr;
    }
    if (!session) {
        j["stations"] = idleStationsJson();
        return j;
    }

    std::vector<Json> rows;
    std::vector<cli::StationStatsSnapshot> stats;
    std::vector<cli::SaveCounts> saves;
    std::shared_ptr<cli::LiveRunner> runner;
    std::shared_ptr<cli::LiveImageSaver> saver;
    {
        std::lock_guard<std::mutex> lock(session->mutex);
        for (const auto& station : session->stations) {
            rows.push_back(stationJson(station.id, station.state, station.camera_message,
                                       part_ids_.next(station.id), station.on_command,
                                       station.flow_revision, nullptr));
            rows.back()["backends"] = station.backends;
            station.fields(rows.back(), session->runner ? session->runner->pairing(rows.size() - 1)
                                                        : station.pairing);
        }
        if (session->finished) {
            stats = session->final_stats;
            saves = session->final_saves;
        } else {
            runner = session->runner;
            saver = session->saver;
        }
    }
    if (runner && run_state == RunState::kRunning) {
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i]["trigger_ready"].is_boolean()) {
                rows[i]["trigger_ready"] = runner->triggerReady(i);
            }
        }
    }
    // 统计在锁外取：要复制和排序耗时样本。
    if (runner) stats = runner->totalStats();
    if (saver) saves = saver->totalCounts();
    auto records = session->recorder->counts(false);
    Json stations = Json::array();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        rows[i]["total"] =
            stationStatsJson(i < stats.size() ? stats[i] : cli::StationStatsSnapshot{},
                             i < saves.size() ? saves[i] : cli::SaveCounts{}, records[i]);
        stations.push_back(std::move(rows[i]));
    }
    j["stations"] = std::move(stations);
    return j;
}

std::vector<std::string> RunManager::stationIds() const {
    std::vector<std::string> ids;
    const std::shared_ptr<const Session> session = currentSession();
    if (!session) return ids;
    for (const auto& station : session->stations) ids.push_back(station.id);
    return ids;
}

bool RunManager::listFrames(const std::string& station_id, std::vector<KeptFrame>* out) const {
    out->clear();
    const std::shared_ptr<const Session> session = currentSession();
    if (!session) return false;
    std::lock_guard<std::mutex> lock(session->mutex);
    const Session::Station* station = session->find(station_id);
    if (station == nullptr) return false;
    out->assign(station->frames.rbegin(), station->frames.rend());
    return true;
}

FrameLookup RunManager::findFrame(const std::string& station_id, std::uint64_t seq,
                                  KeptFrame* out) const {
    const std::shared_ptr<const Session> session = currentSession();
    if (!session) return FrameLookup::kNoStation;
    std::lock_guard<std::mutex> lock(session->mutex);
    const Session::Station* station = session->find(station_id);
    if (station == nullptr) return FrameLookup::kNoStation;
    for (const auto& frame : station->frames) {
        if (frame.seq == seq) {
            *out = frame;
            return FrameLookup::kFound;
        }
    }
    return FrameLookup::kGone;
}

RunManager::FlowSwapSnapshot RunManager::snapshotFlow(const std::string& flow_display_path,
                                                      const std::string& requested_station) const {
    FlowSwapSnapshot snap;
    std::shared_ptr<Session> session;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snap.state = state_;
        if (state_ != RunState::kRunning) return snap;
        session = session_;
    }
    if (!session) {
        snap.state = RunState::kStopped;
        return snap;
    }
    std::lock_guard<std::mutex> lock(session->mutex);
    if (session->finished || !session->runner) {
        snap.state = RunState::kStopped;
        return snap;
    }
    snap.session_ref = session;
    snap.runner = session->runner;
    for (std::size_t i = 0; i < session->stations.size(); ++i) {
        const auto& st = session->stations[i];
        if (st.flow_path == flow_display_path) {
            snap.targets.push_back({i, st.id, st.flow_revision, st.operator_revisions});
        } else if (st.id == requested_station) {
            snap.station_path_changed = true;
        }
    }
    return snap;
}

std::vector<std::string> RunManager::stationsNotRunning(const std::string& op,
                                                        const std::string& revision) const {
    std::vector<std::string> out;
    const auto session = currentSession();
    if (!session) return out;
    std::lock_guard<std::mutex> lock(session->mutex);
    for (const auto& station : session->stations) {
        const auto it = station.operator_revisions.find(op);
        if (it != station.operator_revisions.end() && it->second != revision) {
            out.push_back(station.id);
        }
    }
    return out;
}

Status RunManager::prepareFlowSwap(const FlowSwapSnapshot& snapshot, const std::string& new_text,
                                   const std::string& new_revision, const std::string& base_dir,
                                   PreparedFlowSwap* out, std::string* reason) const {
    *out = PreparedFlowSwap{};
    reason->clear();
    if (!snapshot.runner || snapshot.targets.empty()) return Status::Ok();

    PreparedFlowSwap prepared;
    prepared.text = new_text;
    prepared.new_revision = new_revision;
    prepared.session_ref = snapshot.session_ref;
    prepared.runner = snapshot.runner;
    prepared.targets.reserve(snapshot.targets.size());

    for (const auto& target : snapshot.targets) {
        const std::shared_ptr<const Flow> prev_flow = snapshot.runner->flow(target.index);
        std::unique_ptr<Flow> loaded;
        Status st = Flow::fromJson(new_text, registry_, &loaded, base_dir, prev_flow.get());
        if (!st.ok()) {
            prepared.targets.clear();
            return st;
        }
        st =
            cli::checkStationInputs(snapshot.runner->stationConfig(target.index), loaded->inputs());
        if (!st.ok()) {
            *reason = "inputs_mismatch";
            prepared.targets.clear();
            return st;
        }
        prepared.targets.push_back(
            {target.index, target.station_id, std::shared_ptr<Flow>(std::move(loaded))});
    }
    *out = std::move(prepared);
    return Status::Ok();
}

void RunManager::applyFlowSwap(PreparedFlowSwap* prepared, std::vector<AppliedStation>* applied,
                               std::vector<std::shared_ptr<Flow>>* discarded_flows) {
    applied->clear();
    if (prepared == nullptr || !prepared->runner || !prepared->session_ref) return;
    const auto session = std::static_pointer_cast<Session>(prepared->session_ref);

    for (auto& target : prepared->targets) {
        bool active = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active = state_ == RunState::kRunning && session_ == session;
        }
        if (!active) {
            // 中途已经停止运行：不换也不写入 applied，留给调用方在 plugin_mutex 内释放。
            if (target.next) discarded_flows->push_back(std::move(target.next));
            continue;
        }
        std::uint64_t from_seq = 0;
        std::shared_ptr<Flow> old_flow;
        const Status st = prepared->runner->swapFlow(target.index, std::move(target.next),
                                                     prepared->text, &from_seq, &old_flow);
        if (old_flow) discarded_flows->push_back(std::move(old_flow));
        if (!st.ok()) continue;
        {
            std::lock_guard<std::mutex> lock(session->mutex);
            if (!session->finished && target.index < session->stations.size()) {
                session->stations[target.index].flow_revision = prepared->new_revision;
            }
        }
        applied->push_back({target.station_id, from_seq});
    }
    prepared->targets.clear();
}

}  // namespace station
}  // namespace oi
