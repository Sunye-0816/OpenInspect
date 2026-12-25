// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 相机驱动插件（acquire.gentl）：通过相机厂商自带的 GenTL 驱动（.cti 文件）取图。驱动由用户装厂商
// 软件时带来，我们不带。相机参数用 Aravis 读写，和 acquire.aravis 是同一套代码。
#include <arv.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "gentl_device.h"
#include "gentl_stream.h"
#include "oi/camera.h"
#include "oi/camera_pixels.h"
#include "oi/genicam_features.h"
#include "oi/plugin_api.h"
#include "producer.h"

namespace oi {
namespace acquire_gentl {
namespace {

using Clock = std::chrono::steady_clock;

constexpr char kDriverName[] = "acquire.gentl";
constexpr char kDriverVersion[] = "0.1.0";
constexpr char kDriverLicense[] =
    "Apache-2.0 AND LGPL-2.0-or-later AND LGPL-2.1-or-later AND LGPL-2.1-only AND MIT AND "
    "BSD-3-Clause AND Zlib AND LicenseRef-GenTL-Producer";
constexpr char kDriverSummary[] =
    "Cameras through the GenTL producers (.cti) installed with the software of the camera vendor; "
    "device_timestamp is in nanoseconds";
constexpr char kOptionPrefix[] = "gentl.";
constexpr int kDefaultBufferCount = 8;
// 等不到图时，每隔这么久问一次相机还在不在。
constexpr std::chrono::seconds kAliveCheckInterval{1};

// 不管哪家的驱动，异常都不能跑出插件。
template <typename Function>
Status guarded(const char* what, Function function) {
    try {
        return function();
    } catch (const std::exception& e) {
        return {StatusCode::kInternal, e.what()};
    } catch (...) {
        return {StatusCode::kInternal, std::string("unknown exception in ") + what};
    }
}

class GentlCamera final : public ICamera {
public:
    GentlCamera(std::unique_ptr<DeviceModule> device, ArvDevicePtr arv, int buffer_count)
        : device_(std::move(device)),
          arv_(std::move(arv)),
          info_(device_->info()),
          buffer_count_(buffer_count),
          pool_(buffer_count),
          stream_(*device_) {
        info_.problem = Status::Ok();
        // 地址 0 在 GigE、USB3、CoaXPress 相机上都是能读的版本号，读它没有副作用。
        registers_answer_ = readFirstRegister();
    }

    ~GentlCamera() override {
        stop();
        const std::lock_guard<std::mutex> lock(gentlMutex());
        arv_.reset();
        device_.reset();
    }

    CameraDeviceInfo device() const override { return info_; }

    Status setFeature(const std::string& name, const std::string& value) override {
        return genicam::setFeature(arv_.get(), name, value, started_);
    }

    Status getFeature(const std::string& name, std::string* value) override {
        return genicam::getFeature(arv_.get(), name, value);
    }

    Status getFeatureRange(const std::string& name, CameraFeatureRange* out) override {
        return genicam::getFeatureRange(arv_.get(), name, out);
    }

    Status executeCommand(const std::string& name) override {
        return genicam::executeCommand(arv_.get(), name);
    }

    Status start() override {
        return guarded("start()", [this] { return startNow(); });
    }

    Status stop() override {
        return guarded("stop()", [this] {
            if (!started_) return Status::Ok();
            GError* error = nullptr;
            arv_device_execute_command(arv_.get(), "AcquisitionStop", &error);
            g_clear_error(&error);
            stream_.stop();
            started_ = false;
            genicam::setTlParamsLocked(arv_.get(), false);
            return Status::Ok();
        });
    }

    Status grab(int timeout_ms, Frame* out) override {
        return guarded("grab()", [this, timeout_ms, out] { return grabNow(timeout_ms, out); });
    }

private:
    Status startNow() {
        if (started_) {
            return {StatusCode::kFailedPrecondition, "camera acquisition is already started"};
        }
        StreamSettings settings;
        settings.buffer_count = buffer_count_;
        std::string text;
        Status st = genicam::getFeature(arv_.get(), "PixelFormat", &text);
        if (!st.ok()) return st;
        if (!camera_pixels::parsePixelFormat(text, &settings.format)) {
            return {StatusCode::kInvalidArgument, "unsupported PixelFormat '" + text + "'"};
        }
        gint64 width = 0;
        gint64 height = 0;
        gint64 payload = 0;
        st = readInteger("Width", &width);
        if (st.ok()) st = readInteger("Height", &height);
        if (!st.ok()) return st;
        if (width <= 0 || width > G_MAXINT || height <= 0 || height > G_MAXINT) {
            return {StatusCode::kInvalidArgument, "image width and height must be positive"};
        }
        settings.width = static_cast<int>(width);
        settings.height = static_cast<int>(height);
        std::size_t row_bytes = 0;
        st = camera_pixels::validateDimensions(settings.format, settings.width, settings.height,
                                               &row_bytes);
        if (!st.ok()) return st;
        // 有的相机没有 PayloadSize，由驱动定大小（Stream::start 会查）。
        st = readInteger("PayloadSize", &payload);
        if (!st.ok() && st.code() != StatusCode::kNotFound) return st;
        settings.payload = payload > 0 ? static_cast<std::uint64_t>(payload) : 0;

        genicam::setTlParamsLocked(arv_.get(), true);
        st = stream_.start(settings);
        if (st.ok()) {
            GError* error = nullptr;
            arv_device_execute_command(arv_.get(), "AcquisitionStart", &error);
            if (error != nullptr) {
                st = genicam::mapAravisError(&error, "start acquisition", StatusCode::kUnavailable);
                stream_.stop();
            }
        }
        if (!st.ok()) {
            genicam::setTlParamsLocked(arv_.get(), false);
            return st;
        }
        frame_ids_ = FrameIds{};
        last_alive_ = Clock::now();
        started_ = true;
        return Status::Ok();
    }

    Status grabNow(int timeout_ms, Frame* out) {
        if (out == nullptr) return {StatusCode::kInvalidArgument, "output frame pointer is null"};
        if (timeout_ms < 0) {
            return {StatusCode::kInvalidArgument, "timeout_ms must be non-negative"};
        }
        if (!started_) {
            return {StatusCode::kFailedPrecondition, "camera acquisition has not been started"};
        }
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            FilledBuffer filled;
            // 等得久的话中途醒来看看相机还在不在。
            Status st =
                stream_.wait(std::min(deadline, last_alive_ + kAliveCheckInterval), &filled);
            if (st.code() == StatusCode::kDeadlineExceeded) {
                const Status alive = checkAlive();
                if (!alive.ok()) return alive;
                if (Clock::now() >= deadline) return st;
                continue;
            }
            if (!st.ok()) return st;
            last_alive_ = Clock::now();

            // 转换完马上还给驱动，不让调用方占着驱动的缓冲区。
            ImageView view;
            Image image;
            st = stream_.view(filled, &view);
            if (st.ok() && view.data != nullptr) {
                const camera_pixels::OutputFormat format =
                    camera_pixels::outputFormatOf(view.format);
                image = pool_.acquire(view.width, view.height, format.channels, format.depth);
                st =
                    camera_pixels::convertPixelBuffer(view.format, view.data, view.size, view.width,
                                                      view.height, view.stride, &image);
            }
            stream_.giveBack(filled);
            const std::uint64_t frame_id = frame_ids_.next(view.has_frame_id, view.frame_id);
            if (!st.ok()) return st;
            if (view.data == nullptr) continue;  // 不完整的

            image.camera_id = info_.id;
            image.calibration_id.clear();
            image.timestamp_ns = filled.arrival_ns;
            out->image = std::move(image);
            out->frame_id = frame_id;
            out->device_timestamp = view.device_timestamp;
            return Status::Ok();
        }
    }

    Status readInteger(const char* name, gint64* out) const {
        GError* error = nullptr;
        ArvGcNode* node = arv_device_get_feature(arv_.get(), name);
        if (node == nullptr || !ARV_IS_GC_INTEGER(node)) {
            return {StatusCode::kNotFound, std::string("feature '") + name + "' not found"};
        }
        *out = arv_gc_integer_get_value(ARV_GC_INTEGER(node), &error);
        if (error == nullptr) return Status::Ok();
        return genicam::mapAravisError(&error, std::string("read ") + name,
                                       StatusCode::kUnavailable);
    }

    bool readFirstRegister() const {
        std::uint32_t value = 0;
        return arv_device_read_memory(arv_.get(), 0, sizeof(value), &value, nullptr) != FALSE;
    }

    // 相机拔掉时驱动不一定说，等不到图就读一下寄存器。
    Status checkAlive() {
        const auto now = Clock::now();
        if (now - last_alive_ < kAliveCheckInterval) return Status::Ok();
        last_alive_ = now;
        std::string text;
        if (registers_answer_ ? readFirstRegister()
                              : genicam::getFeature(arv_.get(), "PixelFormat", &text).ok()) {
            return Status::Ok();
        }
        return {StatusCode::kUnavailable, "camera '" + info_.id + "' does not respond"};
    }

    // 相机给的帧号换成 Frame::frame_id：0 只表示没有，所以从 0 开始数的相机（USB3 Vision）加 1。
    struct FrameIds {
        std::uint64_t next(bool available, std::uint64_t id) {
            if (!available || constant) return 0;
            if (!started) {
                started = true;
                offset = id == 0 ? 1 : 0;
            } else if (id == 0 && last == 0) {
                constant = true;  // 一直是 0：驱动没有帧号可给
                return 0;
            }
            last = id;
            return id + offset;
        }
        bool started = false;
        bool constant = false;
        std::uint64_t offset = 0;
        std::uint64_t last = 0;
    };

    std::unique_ptr<DeviceModule> device_;
    ArvDevicePtr arv_;
    CameraDeviceInfo info_;
    int buffer_count_;
    camera_pixels::ImagePool pool_;
    Stream stream_;
    bool started_ = false;
    bool registers_answer_ = false;
    FrameIds frame_ids_;
    Clock::time_point last_alive_{};
};

class GentlCameraDriver final : public ICameraDriver {
public:
    CameraDriverInfo info() const override {
        CameraDriverInfo info;
        info.name = kDriverName;
        info.version = kDriverVersion;
        info.license = kDriverLicense;
        info.summary = kDriverSummary;
        return info;
    }

    bool available() const override {
        try {
            return !findProducerFiles().empty();
        } catch (...) {
            return false;
        }
    }

    Status enumerate(std::vector<CameraDeviceInfo>* out) override {
        return guarded("enumerate()", [out]() -> Status {
            if (out == nullptr) {
                return {StatusCode::kInvalidArgument, "output device list pointer is null"};
            }
            const std::lock_guard<std::mutex> lock(gentlMutex());
            return listDevicesLocked(out);
        });
    }

    Status open(const CameraOpenSpec& spec, std::unique_ptr<ICamera>* out) override {
        return guarded("open()", [&spec, out]() -> Status {
            if (out == nullptr) {
                return {StatusCode::kInvalidArgument, "output camera pointer is null"};
            }
            out->reset();
            if (spec.id.empty()) {
                return {StatusCode::kInvalidArgument, "camera id must not be empty"};
            }
            if (spec.buffer_count < 0) {
                return {StatusCode::kInvalidArgument, "buffer_count must be non-negative"};
            }
            for (const auto& option : spec.options) {
                if (option.first.rfind(kOptionPrefix, 0) == 0) {
                    return {StatusCode::kInvalidArgument,
                            "unknown acquire.gentl option '" + option.first + "'"};
                }
            }
            const int buffer_count =
                spec.buffer_count == 0 ? kDefaultBufferCount : spec.buffer_count;

            std::unique_ptr<GentlCamera> camera;
            {
                const std::lock_guard<std::mutex> lock(gentlMutex());
                std::unique_ptr<DeviceModule> device;
                Status st = openDeviceLocked(spec.id, &device);
                if (!st.ok()) return st;
                ArvDevicePtr arv;
                st = createArvDevice(*device, &arv);
                if (!st.ok()) return st;
                camera =
                    std::make_unique<GentlCamera>(std::move(device), std::move(arv), buffer_count);
            }
            *out = std::move(camera);
            return Status::Ok();
        });
    }
};

std::unique_ptr<ICameraDriver> createDriver() { return std::make_unique<GentlCameraDriver>(); }

}  // namespace
}  // namespace acquire_gentl
}  // namespace oi

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* r, oi::Status* s) {
    if (r == nullptr || s == nullptr) return;
    *s = r->addCameraDriver(&oi::acquire_gentl::createDriver);
}
