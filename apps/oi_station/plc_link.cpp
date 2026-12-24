// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "plc_link.h"

#include <algorithm>
#include <utility>

#include "station_log.h"
#include "time_text.h"

namespace oi {
namespace station {
namespace {

using SteadyClock = std::chrono::steady_clock;

constexpr std::chrono::milliseconds kHeartbeatInterval{500};
constexpr std::chrono::milliseconds kRetryInterval{1000};

std::uint16_t code(PlcResult result) { return static_cast<std::uint16_t>(result); }

std::string addressText(const PlcConfig& config) {
    const bool ipv6 = config.host.find(':') != std::string::npos;
    return (ipv6 ? "[" + config.host + "]" : config.host) + ":" + std::to_string(config.port);
}

}  // namespace

PlcResult plcResult(cli::CycleOutcome outcome) {
    switch (outcome) {
        case cli::CycleOutcome::kPass:
            return PlcResult::kPass;
        case cli::CycleOutcome::kFail:
            return PlcResult::kFail;
        case cli::CycleOutcome::kError:
            return PlcResult::kError;
        case cli::CycleOutcome::kNone:
            break;
    }
    return PlcResult::kNone;
}

PlcResult plcResult(cli::TriggerMiss miss) {
    switch (miss) {
        case cli::TriggerMiss::kNoImage:
            return PlcResult::kNoImage;
        case cli::TriggerMiss::kBusy:
            return PlcResult::kBusy;
        case cli::TriggerMiss::kNotRunning:
        case cli::TriggerMiss::kNotReady:
            break;
    }
    return PlcResult::kNotShot;
}

PlcLink::PlcLink(PlcLinkOptions options) : options_(std::move(options)) {
    const PlcConfig& config = options_.config;
    client_.configure(config.host, static_cast<std::uint16_t>(config.port),
                      static_cast<std::uint8_t>(config.unit_id),
                      static_cast<int>(config.timeout.count()));
    for (const auto& station : config.stations) {
        Channel channel;
        channel.station = station;
        channels_.push_back(std::move(channel));
    }
    snapshot_ = channels_;
}

PlcLink::~PlcLink() { stop(); }

void PlcLink::start(const Json& run_status) {
    running_ = run_status.at("state") == "running";
    for (const auto& item : run_status.at("stations")) {
        for (auto& channel : channels_) {
            if (item.at("id") == channel.station)
                channel.can_shoot = item.at("trigger_ready") == true;
        }
    }
    logInfo("[plc] taking photo signals from " + addressText(options_.config));
    thread_ = std::thread([this] { loop(); });
}

void PlcLink::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    changed_.notify_all();
    if (thread_.joinable()) thread_.join();
}

Json PlcLink::toJson() const {
    std::lock_guard<std::mutex> lock(mutex_);
    Json j;
    j["address"] = addressText(options_.config);
    j["connected"] = connected_;
    j["error"] = error_.empty() ? Json(nullptr) : Json(error_);
    j["stations"] = Json::array();
    for (const auto& channel : snapshot_) {
        Json s;
        s["station"] = channel.station;
        s["number"] = channel.number ? Json(*channel.number) : Json(nullptr);
        s["captured"] = channel.now.captured;
        s["done"] = channel.now.done;
        s["result"] = channel.now.result;
        s["time"] = channel.time.empty() ? Json(nullptr) : Json(channel.time);
        j["stations"].push_back(std::move(s));
    }
    return j;
}

void PlcLink::push(Event event) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) return;
        events_.push_back(std::move(event));
    }
    changed_.notify_all();
}

void PlcLink::onRunState(RunState state, const std::string& /*by*/, const Status* /*error*/,
                         std::chrono::system_clock::time_point /*time*/) {
    Event event;
    event.kind = state == RunState::kRunning ? Event::Kind::kRunning : Event::Kind::kStopped;
    push(std::move(event));
}

void PlcLink::onCycle(const cli::CycleResult& result,
                      std::chrono::system_clock::time_point /*time*/) {
    if (result.trigger_id == 0) return;
    Event event;
    event.kind = Event::Kind::kDone;
    event.station = result.station_id;
    event.trigger_id = result.trigger_id;
    event.result = plcResult(result.outcome);
    push(std::move(event));
}

void PlcLink::onCamera(const cli::CameraEvent& /*event*/, const std::string& /*station_state*/,
                       std::chrono::system_clock::time_point /*time*/) {}

void PlcLink::onTrigger(const cli::TriggerEvent& trigger,
                        std::chrono::system_clock::time_point /*time*/) {
    Event event;
    event.station = trigger.station_id;
    event.trigger_id = trigger.trigger_id;
    switch (trigger.kind) {
        case cli::TriggerEventKind::kReady:
            event.kind = Event::Kind::kReady;
            break;
        case cli::TriggerEventKind::kNotReady:
            event.kind = Event::Kind::kNotReady;
            break;
        case cli::TriggerEventKind::kCaptured:
            event.kind = Event::Kind::kCaptured;
            break;
        case cli::TriggerEventKind::kMissed:
            // 当场被拒绝的，shoot() 已经按返回值答复了。
            if (trigger.trigger_id == 0) return;
            event.kind = Event::Kind::kDone;
            event.result = plcResult(trigger.miss);
            break;
    }
    push(std::move(event));
}

void PlcLink::loop() {
    std::string logged;  // 上次写进日志的错误：PLC 断电一晚不写满日志
    while (true) {
        auto next = SteadyClock::now();
        auto next_beat = next;
        Status st = connect();
        if (st.ok()) {
            if (!logged.empty()) logInfo("[plc] connected to " + addressText(options_.config));
            logged.clear();
            setError("");
        }
        while (st.ok() && waitUntil(next)) {
            handleEvents();
            if (SteadyClock::now() >= next) {
                st = poll();
                next = SteadyClock::now() + options_.config.poll;
            }
            if (st.ok()) st = flush();
            if (st.ok() && SteadyClock::now() >= next_beat) {
                st = beat();
                next_beat = SteadyClock::now() + kHeartbeatInterval;
            }
        }
        if (st.ok()) break;  // 要停了
        setError(st.message());
        if (st.message() != logged) logError("[plc] " + st.message() + "; retrying");
        logged = st.message();
        const auto retry = SteadyClock::now() + kRetryInterval;
        bool go_on = true;
        while (go_on && SteadyClock::now() < retry) {
            go_on = waitUntil(retry);
            handleEvents();
        }
        if (!go_on) return;
    }
    // 停之前发生的也写给 PLC，再告诉它不能触发了。
    handleEvents();
    for (auto& channel : channels_) channel.now.ready = 0;
    flush();
    client_.close();
}

bool PlcLink::waitUntil(SteadyClock::time_point deadline) {
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait_until(lock, deadline, [this] { return stopping_ || !events_.empty(); });
    return !stopping_;
}

void PlcLink::handleEvents() {
    std::vector<Event> events;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        events.swap(events_);
    }
    for (const auto& event : events) {
        if (event.kind == Event::Kind::kRunning || event.kind == Event::Kind::kStopped) {
            running_ = event.kind == Event::Kind::kRunning;
            continue;
        }
        const auto channel =
            std::find_if(channels_.begin(), channels_.end(),
                         [&event](const Channel& c) { return c.station == event.station; });
        if (channel == channels_.end()) continue;
        switch (event.kind) {
            case Event::Kind::kReady:
                channel->can_shoot = true;
                break;
            case Event::Kind::kNotReady:
                channel->can_shoot = false;
                break;
            case Event::Kind::kCaptured:
                if (event.trigger_id == channel->trigger_id)
                    channel->now.captured = *channel->number;
                break;
            case Event::Kind::kDone:
                // 别的地方（界面、OPC UA）给的信号，或者 PLC 已经换了触发号，不关这里的事。
                if (event.trigger_id != channel->trigger_id) break;
                channel->trigger_id = 0;
                channel->now.result = code(event.result);
                channel->now.done = *channel->number;
                break;
            case Event::Kind::kRunning:
            case Event::Kind::kStopped:
                break;
        }
    }
    for (auto& channel : channels_)
        channel.now.ready = static_cast<std::uint16_t>(running_ && channel.can_shoot ? 1 : 0);
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_ = channels_;
}

std::uint16_t PlcLink::statusAddress(std::size_t channel) const {
    return static_cast<std::uint16_t>(static_cast<std::size_t>(options_.config.status_address) + 1 +
                                      channel * kRegistersPerStation);
}

Status PlcLink::connect() {
    Status st = client_.connect();
    if (!st.ok()) return st;
    const std::size_t n = channels_.size();
    std::vector<std::uint16_t> numbers(n);
    st = client_.readRegisters(static_cast<std::uint16_t>(options_.config.command_address),
                               static_cast<std::uint16_t>(n), numbers.data());
    if (!st.ok()) return st;
    std::vector<std::uint16_t> status(1 + n * kRegistersPerStation);
    st = client_.readRegisters(static_cast<std::uint16_t>(options_.config.status_address),
                               static_cast<std::uint16_t>(status.size()), status.data());
    if (!st.ok()) return st;

    if (!synced_) heartbeat_ = status[0];
    handleEvents();
    for (std::size_t i = 0; i < n; ++i) {
        Channel& channel = channels_[i];
        channel.written.reset();  // 断开以前写的不知道写成了没有
        if (channel.number == numbers[i]) continue;
        const std::uint16_t* regs = &status[1 + i * kRegistersPerStation];
        channel.trigger_id = 0;
        channel.number = numbers[i];
        if (numbers[i] == 0) {
            channel.now = {};
        } else if (!synced_ && regs[3] == numbers[i]) {
            // 服务重启以前已经做完的，留着原来的结果。
            channel.now = {0, regs[1], regs[2], regs[3]};
        } else {
            // 没连着的时候来的，不拍：工件可能早就走了。
            channel.now = {0, 0, code(PlcResult::kNotShot), numbers[i]};
            channel.time = formatLocalTime(options_.clock ? options_.clock()
                                                          : std::chrono::system_clock::now());
        }
    }
    synced_ = true;
    handleEvents();
    return flush();
}

Status PlcLink::poll() {
    std::vector<std::uint16_t> numbers(channels_.size());
    Status st = client_.readRegisters(static_cast<std::uint16_t>(options_.config.command_address),
                                      static_cast<std::uint16_t>(numbers.size()), numbers.data());
    if (!st.ok()) return st;
    bool any = false;
    for (std::size_t i = 0; i < numbers.size(); ++i) {
        Channel& channel = channels_[i];
        if (channel.number == numbers[i]) continue;
        any = true;
        // 新的号正好是上次做完的号：先清掉，免得 PLC 把上次的结果当成这一件的。
        if (numbers[i] == 0 || channel.now.done == numbers[i]) {
            channel.now.captured = 0;
            channel.now.result = 0;
            channel.now.done = 0;
            if (numbers[i] != 0) st = flush();
            if (!st.ok()) return st;
        }
        shoot(channel, numbers[i]);
    }
    if (any) handleEvents();
    return Status::Ok();
}

void PlcLink::shoot(Channel& channel, std::uint16_t number) {
    channel.number = number;
    channel.trigger_id = 0;
    if (number == 0) return;
    channel.time =
        formatLocalTime(options_.clock ? options_.clock() : std::chrono::system_clock::now());
    PlcResult refused = PlcResult::kNotShot;
    switch (options_.trigger(channel.station, &channel.trigger_id)) {
        case cli::TriggerReply::kAccepted:
            return;
        case cli::TriggerReply::kBusy:
            refused = PlcResult::kBusy;
            break;
        case cli::TriggerReply::kNoStation:
        case cli::TriggerReply::kNotRunning:
        case cli::TriggerReply::kNotCommand:
        case cli::TriggerReply::kNotReady:
            break;
    }
    channel.trigger_id = 0;
    channel.now.result = code(refused);
    channel.now.done = number;
}

Status PlcLink::flush() {
    for (std::size_t i = 0; i < channels_.size(); ++i) {
        Channel& channel = channels_[i];
        const Registers now = channel.now;
        const auto& old = channel.written;
        const std::uint16_t address = statusAddress(i);
        const bool same = old && old->ready == now.ready && old->captured == now.captured &&
                          old->result == now.result;
        if (!same) {
            const std::uint16_t values[] = {now.ready, now.captured, now.result};
            const Status st = client_.writeRegisters(address, values, 3);
            if (!st.ok()) return st;
        }
        if (!old || old->done != now.done) {
            const Status st =
                client_.writeRegister(static_cast<std::uint16_t>(address + 3), now.done);
            if (!st.ok()) return st;
        }
        channel.written = now;
    }
    return Status::Ok();
}

Status PlcLink::beat() {
    std::vector<std::uint16_t> block{++heartbeat_};
    for (const auto& channel : channels_) {
        for (const std::uint16_t v :
             {channel.now.ready, channel.now.captured, channel.now.result, channel.now.done})
            block.push_back(v);
    }
    return client_.writeRegisters(static_cast<std::uint16_t>(options_.config.status_address),
                                  block.data(), block.size());
}

void PlcLink::setError(const std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    connected_ = error.empty();
    error_ = error;
}

}  // namespace station
}  // namespace oi
