// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "camera_set.h"

#include <algorithm>
#include <thread>

#include "camera_grab_utils.h"
namespace oi::cli {
namespace {
using SteadyClock = std::chrono::steady_clock;

// 分段睡眠的最大单段时长（毫秒），保证停止请求在重连、软件触发和等信号期间快速生效。
constexpr std::int64_t kSleepSliceMs = 20;

// 等信号拍照：一次最多丢这么多帧没人要的旧图。相机不理触发模式、一直出图时也不会丢个没完。
constexpr int kMaxStaleFrames = 256;

// 开始采集之前设好相机：先按顺序设工位文件里的参数，等信号拍照的再设成软件触发。
Status prepareCamera(ICamera& camera, const std::string& station_id, const StationCamera& cam_cfg,
                     bool timed) {
    bool user_set_selector = false;
    for (const auto& feat : cam_cfg.features) {
        const Status st = camera.setFeature(feat.name, feat.value);
        if (!st.ok()) {
            return {st.code(), "station '" + station_id + "': setFeature(" + feat.name + "=" +
                                   feat.value + "): " + st.message()};
        }
        if (feat.name == "TriggerSelector") user_set_selector = true;
    }
    if (timed || cam_cfg.trigger == CameraTrigger::kCommand) {
        const Status st = configureSoftwareTrigger(camera, user_set_selector, false, false);
        if (!st.ok()) {
            return {st.code(), "station '" + station_id +
                                   "': cannot set the camera to software trigger: " + st.message()};
        }
    }
    return Status::Ok();
}

// 丢掉已经到了的帧。返回错误时相机断开了。
Status dropArrivedFrames(ICamera& camera, std::optional<std::uint64_t>* previous = nullptr) {
    Frame frame;
    for (int i = 0; i < kMaxStaleFrames; ++i) {
        const Status st = camera.grab(0, &frame);
        if (st.code() == StatusCode::kDeadlineExceeded) break;
        if (!st.ok()) return st;
        if (previous) *previous = frame.frame_id;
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

}  // namespace

using namespace std::chrono;

void CameraSet::close() {
    for (auto& ch : channels_) {
        ch.head.reset();
        if (ch.camera) ch.camera->stop();
        ch.camera.reset();
        ch.started = false;
        ch.retry = {};
        ch.previous.reset();
    }
    awaiting_ = false;
}
Status CameraSet::prepare(Channel& ch) {
    return prepareCamera(*ch.camera, ch.name, *ch.cfg,
                         !ch.input.empty() && ch.cfg->software_trigger_interval_ms > 0);
}

Status CameraSet::init(const Registry& registry, std::vector<CameraEvent>& waiting) {
    const bool multi = cfg_.cameras.size() > 1;
    channels_.resize(cfg_.cameras.size());
    for (std::size_t i = 0; i < channels_.size(); ++i) {
        auto& ch = channels_[i];
        const auto& cam = cfg_.cameras[i];
        ch.cfg = &cam;
        ch.input = multi ? cam.input : "";
        ch.name = cfg_.id + (multi ? "/" + cam.input : "");
        auto st = registry.createCameraDriver(cam.driver, &ch.driver);
        if (!st.ok())
            return {st.code(), "station '" + ch.name + "': create camera driver '" + cam.driver +
                                   "' failed: " + st.message()};
        st = ch.driver->open(cam.open, &ch.camera);
        if (!st.ok()) {
            ch.camera.reset();
            waiting.push_back({cfg_.id, CameraEventKind::kWaiting, false, st.message(), ch.input});
        } else {
            st = prepare(ch);
            if (!st.ok()) return st;
        }
    }
    const auto& first = cfg_.cameras.front();
    if (multi && first.trigger == CameraTrigger::kCamera && !first.software_trigger_interval_ms)
        pairing_ = PairingStats{cfg_.pair_window_ms, {}, {}};
    return Status::Ok();
}

void CameraSet::lost(Channel& ch, const Status& reason, const Notify& notify, bool retry) {
    for (auto& other : channels_) {
        other.head.reset();
        other.last_ns = 0;
        other.previous.reset();
    }
    ch.started = false;
    awaiting_ = false;
    notify({cfg_.id, retry ? CameraEventKind::kReconnectError : CameraEventKind::kDisconnected,
            retry && ch.ever, reason.message(), ch.input});
    if (ch.camera) ch.camera->stop();
    ch.camera.reset();
    ch.retry = Clock::now() + milliseconds(cfg_.reconnect_interval_ms);
}

bool CameraSet::drain(const Notify& notify) {
    bool ready = true;
    for (auto& ch : channels_) {
        if (ch.started) {
            const auto st = dropArrivedFrames(
                *ch.camera, ch.cfg->software_trigger_interval_ms > 0 ? &ch.previous : nullptr);
            if (!st.ok()) lost(ch, st, notify);
        }
        if (!ch.started) ready = false;
    }
    return ready;
}

bool CameraSet::connect(const Notify& notify) {
    const bool multi = channels_.size() > 1;
    const auto interval = milliseconds(cfg_.reconnect_interval_ms);
    for (auto& ch : channels_)
        if (!ch.camera && ch.retry == Clock::time_point{}) ch.retry = Clock::now() + interval;
    while (!stop_.load()) {
        for (auto& ch : channels_) {
            if (ch.started || stop_.load()) continue;
            const bool retry = !ch.camera;
            Status st;
            if (retry) {
                if (Clock::now() < ch.retry) continue;
                st = ch.driver->open(ch.cfg->open, &ch.camera);
                // 网口相机 open 可能等几秒，先排空其余相机。
                if (multi) drain(notify);
                if (!st.ok() || !ch.camera) {
                    ch.camera.reset();
                    ch.retry = Clock::now() + interval;
                    continue;
                }
                st = prepare(ch);
            }
            if (st.ok()) {
                st = ch.camera->start();
                if (!st.ok() && retry)
                    st = {st.code(), "station '" + ch.name + "': start failed: " + st.message()};
            }
            if (!st.ok()) {
                lost(ch, st, notify, retry);
                continue;
            }
            ch.started = true;
            notify({cfg_.id, CameraEventKind::kConnected, ch.ever, "", ch.input});
            ch.ever = true;
        }
        if (multi ? drain(notify) : channels_.front().started) {
            next_trigger_ = Clock::now();
            return !stop_.load();
        }
        auto wake = Clock::now() + milliseconds(kSleepSliceMs);
        for (auto& ch : channels_)
            if (!ch.started) wake = std::min(wake, ch.retry);
        sleepInterruptibleUntil(stop_, wake);
    }
    return false;
}

void CameraSet::restartAll(const Notify& notify) {
    for (auto& ch : channels_) {
        ch.head.reset();
        ch.previous.reset();
        auto st = ch.camera->stop();
        if (st.ok()) st = ch.camera->start();
        if (!st.ok()) lost(ch, st, notify);
    }
}

bool CameraSet::take(Part& part, const Notify& notify) {
    dropped_ = 0;
    part = {};
    auto deadline = Clock::time_point::max();
    if (!pairing_) {
        const auto interval = milliseconds(cfg_.cameras.front().software_trigger_interval_ms);
        while (Clock::now() < next_trigger_) {
            if (!sleepInterruptibleUntil(
                    stop_, std::min(next_trigger_, Clock::now() + milliseconds(kSleepSliceMs))) ||
                !drain(notify))
                return false;
        }
        if (!drain(notify)) return false;
        for (auto& ch : channels_) {
            auto st = ch.camera->executeCommand("TriggerSoftware");
            if (!st.ok()) {
                lost(ch, st, notify);
                return false;
            }
        }
        const auto now = Clock::now();
        deadline = now + milliseconds(cfg_.grab_timeout_ms);
        next_trigger_ = now + interval;
    }
    return collect(part, notify, deadline);
}

// 每台只拿队头。先不等，再轮流短等；到期后仍要给每个空队头一次非阻塞取图机会。
bool CameraSet::collect(Part& part, const Notify& notify, Clock::time_point deadline) {
    const auto slice = milliseconds(kSleepSliceMs / static_cast<int>(channels_.size()));
    const auto timeout = milliseconds(std::max(cfg_.grab_timeout_ms, cfg_.pair_window_ms));
    bool poll = true;
    while (!stop_.load()) {
        bool complete = true;
        const bool final_poll = Clock::now() >= deadline;
        for (auto& ch : channels_) {
            if (ch.head) continue;
            auto wait = milliseconds::zero();
            if (!poll && !final_poll)
                wait = std::clamp(ceil<milliseconds>(deadline - Clock::now()), milliseconds::zero(),
                                  slice);
            Frame frame;
            auto st = ch.camera->grab(static_cast<int>(wait.count()), &frame);
            if (st.code() == StatusCode::kDeadlineExceeded) {
                complete = false;
                continue;
            }
            if (!st.ok()) {
                lost(ch, st, notify);
                return false;
            }
            auto& ns = frame.image.timestamp_ns;
            if (ns <= 0) ns = duration_cast<nanoseconds>(Clock::now().time_since_epoch()).count();
            if (ch.cfg->trigger != CameraTrigger::kCommand) {
                if (ch.previous) dropped_ += countDroppedFrames(*ch.previous, frame.frame_id);
                ch.previous = frame.frame_id;
            }
            if (pairing_) {
                if (ch.last_ns && ns >= ch.last_ns) {
                    auto& minimum = pairing_->min_interval_ms;
                    const double delta = static_cast<double>(ns - ch.last_ns) / 1e6;
                    if (!minimum || delta < *minimum) minimum = delta;
                }
                ch.last_ns = ns;
            }
            ch.head = std::move(frame);
        }
        if (stop_.load()) return false;
        std::int64_t latest = 0;
        for (auto& ch : channels_)
            if (ch.head) {
                const auto ns = ch.head->image.timestamp_ns;
                if (!part.earliest_ns || ns < part.earliest_ns) part.earliest_ns = ns;
                latest = std::max(latest, ns);
            }
        if (!complete && !final_poll) {
            if (pairing_ && part.earliest_ns)
                deadline = Clock::time_point(
                               duration_cast<Clock::duration>(nanoseconds(part.earliest_ns))) +
                           timeout;
            poll = false;
            continue;
        }
        part.spread_ms = static_cast<double>(latest - part.earliest_ns) / 1e6;
        // 窗口以外的队头是下一件的候选，不提前丢掉。
        for (auto& ch : channels_) {
            if (!ch.head) {
                part.missing.push_back(ch.input);
                continue;
            }
            const auto diff = ch.head->image.timestamp_ns - part.earliest_ns;
            if (pairing_ && nanoseconds(diff) > milliseconds(cfg_.pair_window_ms)) {
                part.missing.push_back(ch.input);
                continue;
            }
            part.images.push_back({ch.input, std::move(*ch.head), static_cast<double>(diff) / 1e6});
            ch.head.reset();
        }
        if (!part.missing.empty())
            part.images.clear();
        else if (pairing_) {
            auto& maximum = pairing_->max_offset_ms;
            maximum = std::max(maximum.value_or(0), part.spread_ms);
        }
        return true;
    }
    return false;
}

Status CameraSet::discard() { return dropArrivedFrames(*channels_.front().camera); }
Status CameraSet::restart() {
    channels_.front().camera->stop();
    return channels_.front().camera->start();
}

Status CameraSet::grab(Frame* frame) {
    const auto& cam = cfg_.cameras.front();
    if (cam.trigger == CameraTrigger::kCommand)
        return shootOnce(*channels_.front().camera, cfg_.grab_timeout_ms, stop_, frame);
    int wait_ms = cfg_.grab_timeout_ms;
    if (cam.software_trigger_interval_ms > 0) {
        if (!awaiting_ && !sleepInterruptibleUntil(stop_, next_trigger_))
            return {StatusCode::kDeadlineExceeded, "stopping"};
        if (Clock::now() >= next_trigger_) {
            const Status st = channels_.front().camera->executeCommand("TriggerSoftware");
            if (!st.ok())
                return {StatusCode::kUnavailable, "TriggerSoftware failed: " + st.message()};
            next_trigger_ =
                Clock::now() + std::chrono::milliseconds(cam.software_trigger_interval_ms);
            awaiting_ = true;
        }
        const auto remaining =
            std::chrono::ceil<std::chrono::milliseconds>(next_trigger_ - Clock::now()).count();
        wait_ms = static_cast<int>(std::clamp<std::int64_t>(remaining, 1, wait_ms));
    }
    const Status st = channels_.front().camera->grab(wait_ms, frame);
    if (st.ok()) {
        awaiting_ = false;
        dropped_ = channels_.front().previous
                       ? countDroppedFrames(*channels_.front().previous, frame->frame_id)
                       : 0;
        channels_.front().previous = frame->frame_id;
    }
    return st;
}
}  // namespace oi::cli
