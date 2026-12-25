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

}  // namespace

void CameraSet::close() {
    if (camera_) camera_->stop();
    camera_.reset();
    awaiting_ = false;
    previous_.reset();
}

Status CameraSet::init(const Registry& registry, std::vector<CameraEvent>& waiting) {
    const auto& cam = cfg_.cameras.front();
    auto st = registry.createCameraDriver(cam.driver, &driver_);
    if (!st.ok())
        return {st.code(), "station '" + cfg_.id + "': create camera driver '" + cam.driver +
                               "' failed: " + st.message()};
    st = driver_->open(cam.open, &camera_);
    if (!st.ok()) {
        camera_.reset();
        waiting.push_back({cfg_.id, CameraEventKind::kWaiting, false, st.message()});
        return Status::Ok();
    }
    return prepareCamera(*camera_, cfg_.id, cam);
}

// 首次打开已在 init 完成。断线只在工位线程内重试，打开失败不反复刷日志。
bool CameraSet::connect(const Notify& notify) {
    const auto& cam = cfg_.cameras.front();
    while (!stop_.load()) {
        const bool retry = !camera_;
        Status st;
        if (retry) {
            if (!sleepInterruptibleUntil(
                    stop_, Clock::now() + std::chrono::milliseconds(cfg_.reconnect_interval_ms)))
                return false;
            st = driver_->open(cam.open, &camera_);
            if (!st.ok() || !camera_) {
                camera_.reset();
                continue;
            }
            st = prepareCamera(*camera_, cfg_.id, cam);
        }
        if (st.ok()) {
            st = camera_->start();
            if (!st.ok() && retry)
                st = {st.code(), "station '" + cfg_.id + "': start failed: " + st.message()};
        }
        if (st.ok()) {
            notify({cfg_.id, CameraEventKind::kConnected, ever_connected_, ""});
            ever_connected_ = true;
            next_trigger_ = Clock::now();
            return true;
        }
        close();
        notify({cfg_.id, retry ? CameraEventKind::kReconnectError : CameraEventKind::kDisconnected,
                ever_connected_, st.message()});
    }
    return false;
}

Status CameraSet::discard() { return dropArrivedFrames(*camera_); }
Status CameraSet::restart() {
    camera_->stop();
    return camera_->start();
}

Status CameraSet::grab(Frame* frame) {
    const auto& cam = cfg_.cameras.front();
    if (cam.trigger == CameraTrigger::kCommand)
        return shootOnce(*camera_, cfg_.grab_timeout_ms, stop_, frame);
    int wait_ms = cfg_.grab_timeout_ms;
    if (cam.software_trigger_interval_ms > 0) {
        if (!awaiting_ && !sleepInterruptibleUntil(stop_, next_trigger_))
            return {StatusCode::kDeadlineExceeded, "stopping"};
        if (Clock::now() >= next_trigger_) {
            const Status st = camera_->executeCommand("TriggerSoftware");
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
    const Status st = camera_->grab(wait_ms, frame);
    if (st.ok()) {
        awaiting_ = false;
        dropped_ = previous_ ? countDroppedFrames(*previous_, frame->frame_id) : 0;
        previous_ = frame->frame_id;
    }
    return st;
}
}  // namespace oi::cli
