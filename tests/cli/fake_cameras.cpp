// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "fake_cameras.h"

#include <cstring>
#include <thread>

namespace fake {
using namespace oi;
using namespace std::chrono;
std::int64_t nowNs() { return duration_cast<nanoseconds>(Clock::now().time_since_epoch()).count(); }
void Sensor::send(int part, std::int64_t ns, int delay) {
    std::lock_guard<std::mutex> lock(mutex);
    queue.push_back({part, ns, Clock::now() + milliseconds(delay)});
}
int number(const Image& img, int index) {
    int data[2];
    std::memcpy(data, img.data.get(), sizeof(data));
    return data[1] == index ? data[0] : -1;
}
namespace {
// 注册表接受无捕获的工厂函数。测试按顺序创建 Bank，各自等工位线程退出再销毁。
Bank* active;
const Status offline{StatusCode::kUnavailable, "offline"};
class Camera final : public ICamera {
    Sensor& s;
    int index;

public:
    explicit Camera(int i) : s(active->camera[i]), index(i) {}
    CameraDeviceInfo device() const override { return {}; }
    Status getFeature(const std::string&, std::string*) override {
        return {StatusCode::kNotFound, ""};
    }
    Status setFeature(const std::string& name, const std::string& value) override {
        if (name == "TriggerSource" && value == "Software") s.software = true;
        return s.fail_feature ? offline : Status::Ok();
    }
    Status executeCommand(const std::string& name) override {
        if (name != "TriggerSoftware" || !s.software || s.offline) return offline;
        const int delay = s.delay_ms;
        int part = ++s.shots;
        if (delay >= 0) s.send(part, nowNs(), delay);
        return Status::Ok();
    }
    Status start() override {
        ++s.starts;
        return s.fail_start ? offline : Status::Ok();
    }
    Status stop() override {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.queue.clear();
        return s.fail_stop ? offline : Status::Ok();
    }
    Status grab(int timeout, Frame* out) override {
        const auto end = Clock::now() + milliseconds(timeout);
        ++s.reads;
        for (;;) {
            if (s.offline) return offline;
            {
                std::lock_guard<std::mutex> lock(s.mutex);
                if (!s.queue.empty() && s.queue.front().due <= Clock::now()) {
                    auto shot = s.queue.front();
                    s.queue.pop_front();
                    out->frame_id = static_cast<std::uint64_t>(shot.part);
                    out->image = Image::allocate(8, 2, 1, PixelDepth::kU8);
                    out->image.timestamp_ns = shot.ns;
                    int data[] = {shot.part, index};
                    std::memcpy(out->image.data.get(), data, sizeof(data));
                    return Status::Ok();
                }
            }
            if (Clock::now() >= end) return {StatusCode::kDeadlineExceeded, "timeout"};
            std::this_thread::sleep_for(microseconds(200));
        }
    }
};
class Driver final : public ICameraDriver {
public:
    CameraDriverInfo info() const override {
        CameraDriverInfo result;
        result.name = "acquire.fake";
        result.version = "1.0.0";
        result.license = "Apache-2.0";
        return result;
    }
    bool available() const override { return true; }
    Status enumerate(std::vector<CameraDeviceInfo>*) override { return Status::Ok(); }
    Status open(const CameraOpenSpec& spec, std::unique_ptr<ICamera>* out) override {
        int i = std::stoi(spec.id);
        auto& s = active->camera[i];
        ++s.opens;
        if (s.offline) return offline;
        *out = std::make_unique<Camera>(i);
        return Status::Ok();
    }
};
}  // namespace
Bank::Bank(int count) {
    active = this;
    registry.addCameraDriver(
        []() -> std::unique_ptr<ICameraDriver> { return std::make_unique<Driver>(); });
    cfg.id = "box";
    cfg.grab_timeout_ms = 400;
    cfg.reconnect_interval_ms = 25;
    for (int i = 0; i < count; ++i) {
        StationCamera cam;
        cam.driver = "acquire.fake";
        cam.open.id = std::to_string(i);
        cam.input = "cam" + cam.open.id;
        cfg.cameras.push_back(cam);
    }
}
}  // namespace fake
