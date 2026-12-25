// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "event_hub.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "image_message.h"
#include "output_json.h"
#include "time_text.h"
#include "users_file.h"

namespace oi {
namespace station {
namespace {

using SteadyClock = std::chrono::steady_clock;

constexpr int kApiVersion = 1;
constexpr int kMinPreviewSide = 16;
constexpr int kMaxPreviewSide = 4096;
constexpr double kMinPreviewFps = 0.1;
constexpr double kMaxPreviewFps = 30.0;
// 还没发 welcome 时，连接线程每次等它多久。
constexpr std::chrono::milliseconds kWelcomeWait{10};

std::shared_ptr<const std::string> textOf(const Json& j) {
    return std::make_shared<const std::string>(dumpJson(j));
}

OutgoingMessage otherMessage(std::shared_ptr<const std::string> data) {
    OutgoingMessage m;
    m.data = std::move(data);
    return m;
}

// 消息的 type；没有或者不是字符串时为空。
std::string messageType(const Json& j) {
    const auto it = j.find("type");
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

// 读一个可以不写的布尔字段：没写或者为 null 时不变。
bool readBool(const Json& j, const char* name, bool* out, std::string* error) {
    const auto it = j.find(name);
    if (it == j.end() || it->is_null()) return true;
    if (!it->is_boolean()) {
        *error = std::string(name) + " must be true or false";
        return false;
    }
    *out = it->get<bool>();
    return true;
}

bool sendError(EventSocket& socket, const std::string& message) {
    Json j;
    j["type"] = "error";
    j["code"] = "InvalidArgument";
    j["message"] = message;
    return socket.sendText(dumpJson(j));
}

}  // namespace

bool Subscription::wantsStation(const std::string& station) const {
    return all_stations || std::find(stations.begin(), stations.end(), station) != stations.end();
}

bool parseSubscription(const Json& j, Subscription* out, std::string* error) {
    if (!j.is_object()) {
        *error = "subscribe must be a JSON object";
        return false;
    }
    Subscription s;
    const auto stations = j.find("stations");
    if (stations != j.end() && !stations->is_null()) {
        if (!stations->is_array()) {
            *error = "stations must be an array of station IDs";
            return false;
        }
        s.all_stations = false;
        for (const auto& id : *stations) {
            if (!id.is_string()) {
                *error = "stations must be an array of station IDs";
                return false;
            }
            s.stations.push_back(id.get<std::string>());
        }
    }
    if (!readBool(j, "results", &s.results, error) || !readBool(j, "stats", &s.stats, error)) {
        return false;
    }
    const auto preview = j.find("preview");
    if (preview != j.end() && !preview->is_null()) {
        if (!preview->is_object()) {
            *error = "preview must be a JSON object";
            return false;
        }
        const auto side = preview->find("max_side");
        if (side != preview->end() && !side->is_null()) {
            // 很大的无符号数换成 int64 会变成负数，也在范围外。
            const std::int64_t v = side->is_number_integer() ? side->get<std::int64_t>() : -1;
            if (v != 0 && (v < kMinPreviewSide || v > kMaxPreviewSide)) {
                *error = "preview.max_side must be 0 or an integer from 16 to 4096";
                return false;
            }
            s.preview_max_side = static_cast<int>(v);
        }
        const auto fps = preview->find("max_fps");
        if (fps != preview->end() && !fps->is_null()) {
            const double f = fps->is_number() ? fps->get<double>() : 0.0;
            if (!(f >= kMinPreviewFps && f <= kMaxPreviewFps)) {
                *error = "preview.max_fps must be a number from 0.1 to 30";
                return false;
            }
            s.preview_max_fps = f;
        }
    }
    *out = std::move(s);
    return true;
}

// ---- OutgoingQueue ----

OutgoingQueue::OutgoingQueue(std::size_t max_messages, std::size_t max_bytes)
    : max_messages_(std::max<std::size_t>(max_messages, 1)), max_bytes_(max_bytes) {}

void OutgoingQueue::push(OutgoingMessage message) {
    std::vector<OutgoingMessage> batch;
    batch.push_back(std::move(message));
    pushBatch(std::move(batch));
}

void OutgoingQueue::pushBatch(std::vector<OutgoingMessage> messages) {
    if (messages.empty()) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (overflowed_) return;
        const auto& first = messages.front();
        if (first.kind == OutgoingMessage::Kind::kPreview) {
            for (auto it = items_.begin(); it != items_.end();) {
                if (it->kind == first.kind && it->station == first.station &&
                    (!first.seq || it->seq != first.seq)) {
                    bytes_ -= it->data->size();
                    it = items_.erase(it);
                    ++dropped_previews_;
                } else
                    ++it;
            }
        }
        for (auto& msg : messages) {
            bytes_ += msg.data->size();
            items_.push_back(std::move(msg));
        }
        while (items_.size() > 1 && (items_.size() > max_messages_ || bytes_ > max_bytes_)) {
            // 只剩一件预览时允许超限，和只有一张超大图时一样。
            const auto& head = items_.front();
            if (head.kind == OutgoingMessage::Kind::kPreview &&
                std::all_of(items_.begin(), items_.end(), [&](const auto& m) {
                    return m.kind == head.kind && m.station == head.station && m.seq == head.seq;
                }))
                break;
            if (!dropOldestLocked(OutgoingMessage::Kind::kPreview) &&
                !dropOldestLocked(OutgoingMessage::Kind::kCycle)) {
                overflowed_ = true;
                break;
            }
        }
    }
    not_empty_.notify_all();
}

bool OutgoingQueue::dropOldestLocked(OutgoingMessage::Kind kind) {
    auto it = std::find_if(items_.begin(), items_.end(),
                           [kind](const auto& m) { return m.kind == kind; });
    if (it == items_.end()) return false;
    const auto seq = it->seq;
    const auto station = it->station;
    const bool preview = kind == OutgoingMessage::Kind::kPreview;
    do {
        if (it->kind == kind && it->seq == seq && it->station == station) {
            bytes_ -= it->data->size();
            it = items_.erase(it);
            if (!preview) {
                ++dropped_cycles_;
                break;
            }
            ++dropped_previews_;
        } else
            ++it;
    } while (it != items_.end());
    return true;
}

bool OutgoingQueue::pop(OutgoingMessage* out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (sending_.empty()) {
        if (items_.empty()) return false;
        // 整件从等待队列移到发送中。发第一张时来了下一件，也要把这件发全。
        do {
            bytes_ -= items_.front().data->size();
            sending_.push_back(std::move(items_.front()));
            items_.pop_front();
        } while (!items_.empty() && sending_.front().kind == OutgoingMessage::Kind::kPreview &&
                 items_.front().kind == sending_.front().kind &&
                 items_.front().seq == sending_.front().seq &&
                 items_.front().station == sending_.front().station);
    }
    *out = std::move(sending_.front());
    sending_.pop_front();
    return true;
}

bool OutgoingQueue::waitNonEmpty(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return not_empty_.wait_for(lock, timeout,
                               [this] { return !sending_.empty() || !items_.empty(); });
}

bool OutgoingQueue::overflowed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return overflowed_;
}

std::size_t OutgoingQueue::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return items_.size();
}

std::size_t OutgoingQueue::bytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return bytes_;
}

void OutgoingQueue::addDroppedCycles(std::uint64_t count) {
    std::lock_guard<std::mutex> lock(mutex_);
    dropped_cycles_ += count;
}

void OutgoingQueue::takeDropped(std::uint64_t* previews, std::uint64_t* cycles) {
    std::lock_guard<std::mutex> lock(mutex_);
    *previews = dropped_previews_;
    *cycles = dropped_cycles_;
    dropped_previews_ = 0;
    dropped_cycles_ = 0;
}

// ---- EventHub ----

struct EventHub::Connection {
    Connection(std::size_t max_messages, std::size_t max_bytes) : queue(max_messages, max_bytes) {}

    OutgoingQueue queue;
    std::atomic<bool> closed{false};  // 连接线程退出了：分发线程把它去掉
    std::mutex mutex;                 // 保护 subscription
    Subscription subscription;
    bool wants_preview = false;  // 计在 preview_connections_ 里；只由连接线程改
    // 每个工位下一张预览图最早什么时候发；只由分发线程用。
    std::map<std::string, SteadyClock::time_point> next_preview;
};

struct EventHub::Event {
    enum class Kind { kRegister, kRunState, kCamera, kCycle, kTriggerMissed, kLock, kBroadcast };
    Kind kind = Kind::kRunState;
    std::chrono::system_clock::time_point time;
    // kRegister：新连接和它的 welcome（连接线程写好 type、api_version、user、role，分发线程补上
    // server_time、run、locks）。
    std::shared_ptr<Connection> connection;
    Json welcome;
    // kRunState
    RunState state = RunState::kStopped;
    std::string by;
    bool failed = false;
    std::string error_code;
    std::string error_message;
    // kCamera
    cli::CameraEvent camera;
    std::string station_state;
    // kCycle：没有连接要预览图时不带图像。
    cli::CycleResult cycle;
    // kTriggerMissed
    cli::TriggerEvent trigger;
    // kLock：哪个文件（lock 的 target、path、stations），解开时 has_lock 为 false。
    LockInfo lock;
    bool has_lock = false;
    // kBroadcast：写好的 config_changed、models_changed 或 replay 消息。
    Json broadcast;
};

EventHub::EventHub(EventHubOptions options) : options_(std::move(options)) {}

EventHub::~EventHub() { stop(); }

std::chrono::system_clock::time_point EventHub::now() const {
    return options_.clock ? options_.clock() : std::chrono::system_clock::now();
}

void EventHub::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_ || stopping_) return;
    started_ = true;
    dispatcher_ = std::thread([this] { dispatchLoop(); });
}

void EventHub::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_all();
    if (dispatcher_.joinable()) dispatcher_.join();
    std::vector<Event> events;  // 在锁外放掉
    std::lock_guard<std::mutex> lock(mutex_);
    events.swap(events_);
    pending_cycles_ = 0;
}

std::size_t EventHub::connectionCount() const { return connection_count_.load(); }

bool EventHub::full() const { return connection_count_.load() >= options_.max_connections; }

bool EventHub::reserveConnection() {
    std::size_t n = connection_count_.load();
    while (n < options_.max_connections) {
        if (connection_count_.compare_exchange_weak(n, n + 1)) return true;
    }
    return false;
}

bool EventHub::push(Event event) {
    Event dropped;  // 在锁外放掉（可能带着图像）
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_ || stopping_) return false;
        if (event.kind == Event::Kind::kCycle) {
            if (pending_cycles_ >= options_.max_pending_cycles) {
                const auto oldest =
                    std::find_if(events_.begin(), events_.end(),
                                 [](const Event& e) { return e.kind == Event::Kind::kCycle; });
                if (oldest != events_.end()) {
                    ++dropped_cycles_[oldest->cycle.station_id];
                    dropped = std::move(*oldest);
                    events_.erase(oldest);
                    --pending_cycles_;
                }
            }
            ++pending_cycles_;
        }
        events_.push_back(std::move(event));
    }
    wake_.notify_one();
    return true;
}

void EventHub::onRunState(RunState state, const std::string& by, const Status* error,
                          std::chrono::system_clock::time_point time) {
    if (connection_count_.load() == 0) return;
    Event e;
    e.kind = Event::Kind::kRunState;
    e.time = time;
    e.state = state;
    e.by = by;
    if (error != nullptr) {
        e.failed = true;
        e.error_code = statusCodeName(error->code());
        e.error_message = error->message();
    }
    push(std::move(e));
}

void EventHub::onLock(LockTarget target, const std::string& path,
                      const std::vector<std::string>& stations, const LockInfo* lock,
                      std::chrono::system_clock::time_point time) {
    if (connection_count_.load() == 0) return;
    Event e;
    e.kind = Event::Kind::kLock;
    e.time = time;
    if (lock != nullptr) {
        e.lock = *lock;
        e.has_lock = true;
    } else {
        e.lock.target = target;
        e.lock.path = path;
        e.lock.stations = stations;
    }
    push(std::move(e));
}

void EventHub::onReplay(const Json& replay) {
    if (connection_count_.load() == 0) return;
    Event e;
    e.kind = Event::Kind::kBroadcast;
    e.broadcast = {{"type", "replay"}, {"time", formatLocalTime(now())}, {"replay", replay}};
    push(std::move(e));
}

void EventHub::configChanged(const std::string& what, const std::vector<std::string>& stations,
                             const std::string& revision, const std::string& by,
                             std::chrono::system_clock::time_point time, const Json* applied) {
    if (connection_count_.load() == 0) return;
    Event e;
    e.kind = Event::Kind::kBroadcast;
    e.time = time;
    Json& j = e.broadcast;
    j["type"] = "config_changed";
    j["time"] = formatLocalTime(time);
    j["what"] = what;
    j["stations"] = Json::array();
    for (const auto& s : stations) j["stations"].push_back(s);
    j["revision"] = revision.empty() ? Json(nullptr) : Json(revision);
    if (applied != nullptr) j["applied"] = *applied;
    j["by"] = by.empty() ? Json(nullptr) : Json(by);
    push(std::move(e));
}

void EventHub::modelsChanged(const std::string& model, const std::string& change,
                             const std::string& by, std::chrono::system_clock::time_point time) {
    if (connection_count_.load() == 0) return;
    Event e;
    e.kind = Event::Kind::kBroadcast;
    e.time = time;
    e.broadcast = {{"type", "models_changed"},
                   {"time", formatLocalTime(time)},
                   {"model", model},
                   {"change", change},
                   {"by", by}};
    push(std::move(e));
}

void EventHub::fontsChanged(const std::string& font, const std::string& change,
                            const std::string& by, std::chrono::system_clock::time_point time) {
    if (connection_count_.load() == 0) return;
    Event e;
    e.kind = Event::Kind::kBroadcast;
    e.time = time;
    e.broadcast = {{"type", "fonts_changed"},
                   {"time", formatLocalTime(time)},
                   {"font", font},
                   {"change", change},
                   {"by", by}};
    push(std::move(e));
}

void EventHub::pythonChanged(const std::string& name, const std::string& change,
                             const std::string& by, std::chrono::system_clock::time_point time) {
    if (connection_count_.load() == 0) return;
    Event e;
    e.kind = Event::Kind::kBroadcast;
    e.time = time;
    e.broadcast = {{"type", "python_changed"},
                   {"time", formatLocalTime(time)},
                   {"operator", name.empty() ? Json(nullptr) : Json(name)},
                   {"change", change},
                   {"by", by}};
    push(std::move(e));
}

void EventHub::accelerationCheck(const Json& check, std::chrono::system_clock::time_point time) {
    if (connection_count_.load() == 0) return;
    Event e;
    e.kind = Event::Kind::kBroadcast;
    e.time = time;
    e.broadcast = {
        {"type", "acceleration_check"}, {"time", formatLocalTime(time)}, {"check", check}};
    push(std::move(e));
}

void EventHub::accelerationChanged(const Json& acceleration, const std::string& by,
                                   std::chrono::system_clock::time_point time) {
    if (connection_count_.load() == 0) return;
    Event e;
    e.kind = Event::Kind::kBroadcast;
    e.time = time;
    e.broadcast = {{"type", "acceleration"},
                   {"time", formatLocalTime(time)},
                   {"acceleration", acceleration},
                   {"by", by.empty() ? Json(nullptr) : Json(by)}};
    push(std::move(e));
}

void EventHub::trainingJob(const Json& job, const Json& epoch_result,
                           std::chrono::system_clock::time_point time) {
    if (connection_count_.load() == 0) return;
    Event e;
    e.kind = Event::Kind::kBroadcast;
    e.time = time;
    e.broadcast["type"] = "training_job";
    e.broadcast["time"] = formatLocalTime(time);
    e.broadcast["job"] = job;
    e.broadcast["epoch_result"] = epoch_result;
    push(std::move(e));
}

void EventHub::onCycle(const cli::CycleResult& result, std::chrono::system_clock::time_point time) {
    if (connection_count_.load() == 0) return;
    Event e;
    e.kind = Event::Kind::kCycle;
    e.time = time;
    e.cycle = result;
    if (preview_connections_.load() == 0) {
        e.cycle.image = Image();
        for (auto& img : e.cycle.images) img.image.data.reset();
    }
    push(std::move(e));
}

void EventHub::onCamera(const cli::CameraEvent& event, const std::string& station_state,
                        std::chrono::system_clock::time_point time) {
    if (connection_count_.load() == 0) return;
    Event e;
    e.kind = Event::Kind::kCamera;
    e.time = time;
    e.camera = event;
    e.station_state = station_state;
    push(std::move(e));
}

void EventHub::onTrigger(const cli::TriggerEvent& event,
                         std::chrono::system_clock::time_point time) {
    if (event.kind != cli::TriggerEventKind::kMissed || connection_count_.load() == 0) return;
    Event e;
    e.kind = Event::Kind::kTriggerMissed;
    e.time = time;
    e.trigger = event;
    push(std::move(e));
}

void EventHub::dispatchLoop() {
    std::vector<std::shared_ptr<Connection>> connections;
    std::vector<Event> events;
    std::map<std::string, std::uint64_t> dropped;
    auto next_stats = SteadyClock::now() + options_.stats_interval;
    for (;;) {
        events.clear();
        dropped.clear();
        {
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait_until(lock, next_stats,
                             [this] { return stopping_.load() || !events_.empty(); });
            if (stopping_) break;
            events.swap(events_);
            pending_cycles_ = 0;
            dropped.swap(dropped_cycles_);
        }
        connections.erase(
            std::remove_if(connections.begin(), connections.end(),
                           [](const std::shared_ptr<Connection>& c) { return c->closed.load(); }),
            connections.end());
        // 在分发线程的队列里就丢掉的结果，算订阅了这个工位结果的连接丢的。
        for (const auto& entry : dropped) {
            for (const auto& c : connections) {
                std::lock_guard<std::mutex> lock(c->mutex);
                if (c->subscription.results && c->subscription.wantsStation(entry.first)) {
                    c->queue.addDroppedCycles(entry.second);
                }
            }
        }
        for (auto& event : events) dispatch(event, connections);
        const auto steady_now = SteadyClock::now();
        if (steady_now >= next_stats) {
            sendStats(connections);
            next_stats += options_.stats_interval;
            if (next_stats <= steady_now) next_stats = steady_now + options_.stats_interval;
        }
    }
}

void EventHub::dispatch(Event& event, std::vector<std::shared_ptr<Connection>>& connections) {
    switch (event.kind) {
        case Event::Kind::kRegister: {
            Json& w = event.welcome;
            w["server_time"] = formatLocalTime(now());
            w["run"] = options_.run_status ? options_.run_status() : Json(nullptr);
            w["locks"] = options_.locks_status ? options_.locks_status() : Json::array();
            event.connection->queue.push(otherMessage(textOf(w)));
            connections.push_back(std::move(event.connection));
            return;
        }
        case Event::Kind::kRunState: {
            Json j;
            j["type"] = "run_state";
            j["time"] = formatLocalTime(event.time);
            j["state"] = runStateName(event.state);
            j["by"] = event.by.empty() ? Json(nullptr) : Json(event.by);
            if (event.failed) {
                Json e;
                e["code"] = event.error_code;
                e["message"] = event.error_message;
                j["error"] = std::move(e);
            } else {
                j["error"] = nullptr;
            }
            const auto data = textOf(j);
            for (const auto& c : connections) c->queue.push(otherMessage(data));
            return;
        }
        case Event::Kind::kCamera: {
            Json j;
            j["type"] = "camera";
            j["time"] = formatLocalTime(event.time);
            j["station"] = event.camera.station_id;
            if (!event.camera.input.empty()) j["input"] = event.camera.input;
            j["event"] = cameraEventName(event.camera.kind);
            j["is_reconnect"] = event.camera.is_reconnect;
            j["message"] = event.camera.message;
            j["station_state"] = event.station_state;
            const auto data = textOf(j);
            for (const auto& c : connections) {
                bool wanted = false;
                {
                    std::lock_guard<std::mutex> lock(c->mutex);
                    wanted = c->subscription.wantsStation(event.camera.station_id);
                }
                if (wanted) c->queue.push(otherMessage(data));
            }
            return;
        }
        case Event::Kind::kCycle:
            dispatchCycle(event, connections);
            return;
        case Event::Kind::kTriggerMissed: {
            const cli::TriggerEvent& t = event.trigger;
            Json j;
            j["type"] = "trigger_missed";
            j["time"] = formatLocalTime(event.time);
            j["station"] = t.station_id;
            j["trigger_id"] = t.trigger_id == 0 ? Json(nullptr) : Json(t.trigger_id);
            j["reason"] = triggerMissName(t.miss);
            if (t.multi || !t.missing.empty()) j["missing"] = t.missing;
            OutgoingMessage m;
            m.kind = OutgoingMessage::Kind::kCycle;
            m.station = t.station_id;
            m.data = textOf(j);
            for (const auto& c : connections) {
                bool wanted = false;
                {
                    std::lock_guard<std::mutex> lock(c->mutex);
                    wanted = c->subscription.results && c->subscription.wantsStation(t.station_id);
                }
                if (wanted) c->queue.push(m);
            }
            return;
        }
        case Event::Kind::kLock: {
            Json j;
            j["type"] = "lock";
            j["time"] = formatLocalTime(event.time);
            j["target"] = lockTargetName(event.lock.target);
            j["path"] = event.lock.path;
            j["stations"] = Json::array();
            for (const auto& s : event.lock.stations) j["stations"].push_back(s);
            j["lock"] = event.has_lock ? lockToJson(event.lock) : Json(nullptr);
            const auto data = textOf(j);
            for (const auto& c : connections) c->queue.push(otherMessage(data));
            return;
        }
        case Event::Kind::kBroadcast: {
            const auto data = textOf(event.broadcast);
            for (const auto& c : connections) c->queue.push(otherMessage(data));
            return;
        }
    }
}

void EventHub::dispatchCycle(const Event& event,
                             const std::vector<std::shared_ptr<Connection>>& connections) {
    const cli::CycleResult& r = event.cycle;
    std::shared_ptr<const std::string> cycle_text;  // 第一个要的连接来了再转
    std::map<int, std::vector<OutgoingMessage>> previews;  // 按长边，几个连接共用
    const auto steady_now = SteadyClock::now();
    for (const auto& c : connections) {
        bool results = false;
        int max_side = 0;
        double max_fps = 0.0;
        {
            std::lock_guard<std::mutex> lock(c->mutex);
            if (!c->subscription.wantsStation(r.station_id)) continue;
            results = c->subscription.results;
            max_side = c->subscription.preview_max_side;
            max_fps = c->subscription.preview_max_fps;
        }
        if (results) {
            if (!cycle_text) {
                Json j;
                j["type"] = "cycle";
                j.update(cycleFields(r, event.time));
                j["trigger_id"] = r.trigger_id == 0 ? Json(nullptr) : Json(r.trigger_id);
                j["outputs"] = outputsToJson(r.outputs, r.output_inputs.get());
                cycle_text = textOf(j);
            }
            OutgoingMessage m;
            m.kind = OutgoingMessage::Kind::kCycle;
            m.station = r.station_id;
            m.data = cycle_text;
            c->queue.push(std::move(m));
        }
        if (max_side <= 0 || r.image.empty()) continue;

        // 每秒最多 max_fps 件：按时间表发，跟得上时间隔均匀，落后了从现在重新算。
        const auto interval = std::chrono::duration_cast<SteadyClock::duration>(
            std::chrono::duration<double>(1.0 / max_fps));
        SteadyClock::time_point& next = c->next_preview[r.station_id];
        if (next - steady_now > interval) next = steady_now;  // 刚把 max_fps 调大
        if (steady_now < next) continue;
        const auto scheduled = next + interval;
        next = scheduled > steady_now ? scheduled : steady_now + interval;

        auto [it, inserted] = previews.try_emplace(max_side);
        auto& batch = it->second;
        if (inserted) {
            auto encode = [&](const Image& image, std::uint64_t frame, const std::string& input) {
                auto small = downscaleTo8Bit(image, max_side);
                if (small.empty()) return false;
                auto header =
                    imageMessageHeader("preview", r.station_id, r.seq, frame, 0, 0, small, image);
                if (!input.empty()) header["input"] = input;
                OutgoingMessage m;
                m.kind = OutgoingMessage::Kind::kPreview;
                m.binary = true;
                m.station = r.station_id;
                m.seq = r.seq;
                m.data = std::make_shared<const std::string>(encodeImageMessage(header, small));
                batch.push_back(std::move(m));
                return true;
            };
            if (r.images.empty())
                encode(r.image, r.frame_id, "");
            else
                for (auto& img : r.images)
                    if (!encode(img.image, img.frame_id, img.input)) {
                        batch.clear();
                        break;
                    }
        }
        c->queue.pushBatch(batch);
    }
}

void EventHub::sendStats(const std::vector<std::shared_ptr<Connection>>& connections) {
    if (!options_.take_stats) return;
    std::vector<Connection*> wanted;
    for (const auto& c : connections) {
        std::lock_guard<std::mutex> lock(c->mutex);
        if (c->subscription.stats) wanted.push_back(c.get());
    }
    if (wanted.empty()) {
        options_.take_stats(nullptr);  // 只清零区间统计，有人订阅时第一条也是一秒的
        return;
    }
    Json stations;
    if (!options_.take_stats(&stations)) return;
    Json j;
    j["type"] = "stats";
    j["time"] = formatLocalTime(now());
    j["stations"] = std::move(stations);
    const auto data = textOf(j);
    for (Connection* c : wanted) c->queue.push(otherMessage(data));
}

void EventHub::setSubscription(Connection& connection, Subscription subscription) {
    const bool wants_preview = subscription.preview_max_side > 0;
    {
        std::lock_guard<std::mutex> lock(connection.mutex);
        connection.subscription = std::move(subscription);
    }
    if (wants_preview != connection.wants_preview) {
        connection.wants_preview = wants_preview;
        if (wants_preview) {
            preview_connections_.fetch_add(1);
        } else {
            preview_connections_.fetch_sub(1);
        }
    }
}

bool EventHub::handleClientMessage(EventSocket& socket, Connection& connection,
                                   const std::string& text) {
    const Json j = Json::parse(text, nullptr, false);
    std::string error;
    if (!j.is_object()) {
        error = "messages must be JSON objects";
    } else {
        const std::string type = messageType(j);
        if (type == "subscribe") {
            Subscription subscription;
            if (parseSubscription(j, &subscription, &error)) {
                setSubscription(connection, std::move(subscription));
                return true;
            }
        } else if (type == "hello") {
            error = "hello was already received";
        } else {
            error = "unknown message type; the service accepts only subscribe";
        }
    }
    return sendError(socket, error);
}

void EventHub::serve(EventSocket& socket, const EventClient& client) {
    if (!reserveConnection()) {
        socket.close(kCloseTryAgainLater, "too many connections");
        return;
    }
    struct Release {
        std::atomic<std::size_t>& count;
        ~Release() { count.fetch_sub(1); }
    } release{connection_count_};

    // 4.1：先等 hello。
    const auto deadline = SteadyClock::now() + options_.hello_timeout;
    std::string text;
    for (;;) {
        if (stopping_) {
            socket.close(kCloseGoingAway, "the service is exiting");
            return;
        }
        const EventSocket::ReadResult read = socket.read(&text);
        if (read == EventSocket::ReadResult::kClosed) return;
        if (read == EventSocket::ReadResult::kText) break;
        if (read == EventSocket::ReadResult::kBinary) {
            socket.close(kCloseBadHello, "the first message must be a hello");
            return;
        }
        if (SteadyClock::now() >= deadline) {
            socket.close(kCloseBadHello, "no hello in time");
            return;
        }
    }
    const Json hello = Json::parse(text, nullptr, false);
    if (!hello.is_object() || messageType(hello) != "hello") {
        socket.close(kCloseBadHello, "the first message must be a hello");
        return;
    }
    std::string token;
    bool has_token = false;
    const auto token_field = hello.find("token");
    if (token_field != hello.end() && !token_field->is_null()) {
        if (!token_field->is_string()) {
            socket.close(kCloseBadHello, "token must be a string or null");
            return;
        }
        token = token_field->get<std::string>();
        has_token = true;
    }
    Subscription subscription;
    const auto subscribe = hello.find("subscribe");
    if (subscribe != hello.end() && !subscribe->is_null()) {
        std::string error;
        if (!parseSubscription(*subscribe, &subscription, &error)) {
            socket.close(kCloseBadHello, "subscribe: " + error);
            return;
        }
    }

    // 第 2 节：带了令牌就按令牌（不对时本机来的也断开，界面才知道要重新登录）；没带令牌的，本机来的
    // 按 viewer，别的电脑来的要先登录。
    TokenIdentity identity;
    if (has_token) {
        const TokenCheck check =
            options_.check_token ? options_.check_token(token, &identity) : TokenCheck::kInvalid;
        if (check != TokenCheck::kValid) {
            socket.close(kCloseUnauthenticated, check == TokenCheck::kExpired
                                                    ? "the token has expired, log in again"
                                                    : "unknown token, log in again");
            return;
        }
    } else if (!client.local) {
        socket.close(kCloseUnauthenticated, "connections from other computers must log in first");
        return;
    }

    // 经分发线程登记：welcome 排在这个连接的第一条，之后的事件一条不漏。
    auto connection =
        std::make_shared<Connection>(options_.queue_max_messages, options_.queue_max_bytes);
    setSubscription(*connection, std::move(subscription));
    struct Unregister {
        EventHub& hub;
        Connection& connection;
        ~Unregister() {
            connection.closed = true;
            if (connection.wants_preview) hub.preview_connections_.fetch_sub(1);
        }
    } unregister{*this, *connection};
    Event registration;
    registration.kind = Event::Kind::kRegister;
    registration.connection = connection;
    registration.welcome["type"] = "welcome";
    registration.welcome["api_version"] = kApiVersion;
    registration.welcome["user"] = has_token ? Json(identity.user) : Json(nullptr);
    registration.welcome["role"] = roleName(has_token ? identity.role : Role::kViewer);
    if (!push(std::move(registration))) {
        socket.close(kCloseGoingAway, "the service is exiting");
        return;
    }

    auto next_token_check = SteadyClock::now() + options_.token_check_interval;
    auto next_dropped = SteadyClock::now();
    bool welcomed = false;
    OutgoingMessage message;
    for (;;) {
        if (stopping_) {
            socket.close(kCloseGoingAway, "the service is exiting");
            return;
        }
        for (;;) {
            // 发的时候也可能溢出：溢出了就不再发剩下的。
            if (connection->queue.overflowed()) {
                socket.close(kCloseTooSlow, "the client reads too slowly");
                return;
            }
            if (!connection->queue.pop(&message)) break;
            const bool sent =
                message.binary ? socket.sendBinary(*message.data) : socket.sendText(*message.data);
            message = OutgoingMessage();
            if (!sent) return;
            welcomed = true;  // 第一条一定是 welcome
        }
        const auto steady_now = SteadyClock::now();
        if (has_token && steady_now >= next_token_check) {
            next_token_check = steady_now + options_.token_check_interval;
            TokenIdentity now_identity;
            const TokenCheck check = options_.check_token
                                         ? options_.check_token(token, &now_identity)
                                         : TokenCheck::kInvalid;
            if (check != TokenCheck::kValid) {
                socket.close(kCloseUnauthenticated, check == TokenCheck::kExpired
                                                        ? "the token has expired, log in again"
                                                        : "the token is no longer valid");
                return;
            }
        }
        if (!welcomed) {
            // welcome 发出去以前不读客户端的消息：回的 error 不能跑到 welcome 前面。
            connection->queue.waitNonEmpty(kWelcomeWait);
            continue;
        }
        if (steady_now >= next_dropped) {
            std::uint64_t previews = 0;
            std::uint64_t cycles = 0;
            connection->queue.takeDropped(&previews, &cycles);
            if (previews != 0 || cycles != 0) {
                Json j;
                j["type"] = "dropped";
                j["time"] = formatLocalTime(now());
                j["previews"] = previews;
                j["cycles"] = cycles;
                if (!socket.sendText(dumpJson(j))) return;
                next_dropped = steady_now + options_.dropped_interval;
            }
        }
        switch (socket.read(&text)) {
            case EventSocket::ReadResult::kClosed:
                return;
            case EventSocket::ReadResult::kTimeout:
                break;
            case EventSocket::ReadResult::kBinary:
                if (!sendError(socket, "the service accepts only JSON text messages")) return;
                break;
            case EventSocket::ReadResult::kText:
                if (!handleClientMessage(socket, *connection, text)) return;
                break;
        }
    }
}

}  // namespace station
}  // namespace oi
