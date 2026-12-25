// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 测试插件：相机驱动 acquire.test_pattern，不接相机也能连续出图（任务 023）。给界面的端到端测试、
// oi_cli live 的测试和没有相机时演示用。只在测试里编译，输出到 bin/test_plugins/，不放进
// bin/plugins/，不随发行版。
//
// 图：暗的渐变背景加上每 64 像素一条网格线（最亮 80），中间一行有个亮块（220）
// 从左往右走，每帧挪 7 像素，走到头从左边重来。亮块平时 3×3，每 4 帧有一帧是 4×4。
// 配合流程 tests/data/cli/count_bright.json（数亮于 100 的像素，不超过 10 个是 PASS），
// 平时 PASS，每 4 帧一次 FAIL。
//
// 相机 ID 是 pattern-1 ~ pattern-64，enumerate() 只列前 4 台。特性（值都是字符串）：
//   Width、Height：16~4096，默认 640×480；
//   PixelFormat：Mono8（默认）、Mono16（数值放在高 8 位，同真相机左移到高位的约定）、BGR8；
//   AcquisitionFrameRate：每秒几帧，0.1~1000，默认 10；
//   TriggerSelector（只有 FrameStart）、TriggerMode（Off、On）、TriggerSource（Software、Line1）、
//   ExposureTime（微秒，默认 5000）：TriggerMode 为 On 时不自己出图。TriggerSource 为 Software
//   时每执行一次 TriggerSoftware 出一帧，过了曝光时间才到；为 Line1 时没有人给信号，一直不出图。
//   Gain（dB，0~24，默认 0）、ExposureAuto、GainAuto（Off、Once、Continuous，默认 Off）：
//   ExposureAuto 不是 Off 时不能设 ExposureTime，每出一帧它自己往 20000 走一半；GainAuto 不是 Off
//   时不能设 Gain；
//   SceneLight（Fixed、Real，默认 Fixed）：Fixed 时图的亮度就是上面写的，不管曝光和增益；Real 时像
//   真的相机，亮度和曝光时间、增益的倍数成正比，默认的曝光和增益拍出来和 Fixed
//   一样亮，太亮时停在最亮。
// 采集中不能改宽高和像素格式。帧号从 1 起连续递增，不丢帧：取图跟不上帧率时下一帧马上给，
// 之后从那一刻起重新按帧率算，不补发积压的帧（节拍由取图的一方决定，测试的结果才稳定）。
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <locale>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "oi/plugin_api.h"

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kMinSide = 16;
constexpr int kMaxSide = 4096;
constexpr double kMinRate = 0.1;
constexpr double kMaxRate = 1000.0;
constexpr int kMaxCameras = 64;
constexpr int kListedCameras = 4;
constexpr int kStep = 7;
constexpr int kBlockSide = 3;
constexpr int kBigBlockSide = 4;
constexpr std::uint64_t kBigEvery = 4;
constexpr int kGridSpacing = 64;
constexpr std::uint8_t kGridLevel = 80;
constexpr std::uint8_t kBlockLevel = 220;
const char* const kIdPrefix = "pattern-";

// 曝光时间的范围（微秒）。
constexpr int kMaxExposureUs = 10000000;
// 这个曝光时间、增益 0 时，图的亮度是文件开头写的那样。
constexpr int kNormalExposureUs = 5000;
constexpr int kAutoExposureUs = 20000;
constexpr double kMaxGainDb = 24.0;

enum class Format { kMono8, kMono16, kBgr8 };

const char* formatName(Format f) {
    switch (f) {
        case Format::kMono16:
            return "Mono16";
        case Format::kBgr8:
            return "BGR8";
        default:
            return "Mono8";
    }
}

bool parseFormat(const std::string& s, Format* out) {
    if (s == "Mono8") {
        *out = Format::kMono8;
    } else if (s == "Mono16") {
        *out = Format::kMono16;
    } else if (s == "BGR8") {
        *out = Format::kBgr8;
    } else {
        return false;
    }
    return true;
}

// 十进制整数，不许有正负号、空白和别的字符。
bool parseInt(const std::string& s, int lo, int hi, int* out) {
    if (s.empty() || s.size() > 9) return false;
    int v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
    }
    if (v < lo || v > hi) return false;
    *out = v;
    return true;
}

// 十进制小数，不受全局 locale 影响。
bool parseDecimal(const std::string& s, double lo, double hi, double* out) {
    if (s.empty() || s.find_first_not_of("0123456789.") != std::string::npos) return false;
    std::istringstream in(s);
    in.imbue(std::locale::classic());
    double v = 0.0;
    in >> v;
    if (in.fail() || !in.eof() || !(v >= lo && v <= hi)) return false;
    *out = v;
    return true;
}

std::string formatDecimal(double v) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out.precision(15);
    out << v;
    return out.str();
}

// 打开着的相机：同一台相机同时只能打开一次（camera.h 的约定）。
std::mutex g_open_mutex;
std::set<std::string> g_open_ids;

// "pattern-<1~64>" 里的编号，不是这种 ID（包括 "pattern-01" 这样带前导零的）时为 0。
int cameraNumber(const std::string& id) {
    const std::string prefix = kIdPrefix;
    if (id.compare(0, prefix.size(), prefix) != 0) return 0;
    int n = 0;
    if (!parseInt(id.substr(prefix.size()), 1, kMaxCameras, &n)) return 0;
    return id == prefix + std::to_string(n) ? n : 0;
}

oi::CameraDeviceInfo deviceInfo(int number) {
    oi::CameraDeviceInfo info;
    info.id = kIdPrefix + std::to_string(number);
    info.vendor = "OpenInspect";
    info.model = "TestPattern";
    info.serial = std::to_string(number);
    info.transport = "sim";
    return info;
}

class PatternCamera final : public oi::ICamera {
public:
    explicit PatternCamera(oi::CameraDeviceInfo info) : info_(std::move(info)) {}

    ~PatternCamera() override {
        std::lock_guard<std::mutex> lock(g_open_mutex);
        g_open_ids.erase(info_.id);
    }

    oi::CameraDeviceInfo device() const override { return info_; }

    oi::Status setFeature(const std::string& name, const std::string& value) override {
        const bool geometry = name == "Width" || name == "Height" || name == "PixelFormat";
        if (geometry && started_) {
            return {oi::StatusCode::kFailedPrecondition,
                    name + " cannot change during acquisition"};
        }
        if ((name == "ExposureTime" && exposure_auto_ != "Off") ||
            (name == "Gain" && gain_auto_ != "Off")) {
            return {oi::StatusCode::kFailedPrecondition, name + " is controlled by the camera"};
        }
        bool ok = false;
        if (name == "Width") {
            ok = parseInt(value, kMinSide, kMaxSide, &width_);
        } else if (name == "Height") {
            ok = parseInt(value, kMinSide, kMaxSide, &height_);
        } else if (name == "PixelFormat") {
            ok = parseFormat(value, &format_);
        } else if (name == "AcquisitionFrameRate") {
            double rate = 0.0;
            ok = parseDecimal(value, kMinRate, kMaxRate, &rate);
            if (ok) {
                rate_ = rate;
                // 改帧率从下一帧起算，已经出的帧号不变。
                if (started_) rebase(Clock::now());
            }
        } else if (name == "TriggerSelector") {
            ok = value == "FrameStart";
        } else if (name == "TriggerMode") {
            ok = value == "On" || value == "Off";
            if (ok) {
                triggered_ = value == "On";
                shots_.clear();
                if (started_) rebase(Clock::now());
            }
        } else if (name == "TriggerSource") {
            ok = value == "Software" || value == "Line1";
            if (ok) software_ = value == "Software";
        } else if (name == "ExposureTime") {
            ok = parseInt(value, 1, kMaxExposureUs, &exposure_us_);
        } else if (name == "Gain") {
            ok = parseDecimal(value, 0.0, kMaxGainDb, &gain_db_);
        } else if (name == "ExposureAuto" || name == "GainAuto") {
            ok = value == "Off" || value == "Once" || value == "Continuous";
            if (ok) (name == "GainAuto" ? gain_auto_ : exposure_auto_) = value;
        } else if (name == "SceneLight") {
            ok = value == "Fixed" || value == "Real";
            if (ok) real_light_ = value == "Real";
        } else {
            return {oi::StatusCode::kNotFound, "the test pattern camera has no feature " + name};
        }
        if (!ok) {
            return {oi::StatusCode::kInvalidArgument, "bad value for " + name + ": " + value};
        }
        if (started_ && real_light_) makeBackground();
        return oi::Status::Ok();
    }

    oi::Status getFeature(const std::string& name, std::string* value) override {
        if (name == "Width") {
            *value = std::to_string(width_);
        } else if (name == "Height") {
            *value = std::to_string(height_);
        } else if (name == "PixelFormat") {
            *value = formatName(format_);
        } else if (name == "AcquisitionFrameRate") {
            *value = formatDecimal(rate_);
        } else if (name == "TriggerSelector") {
            *value = "FrameStart";
        } else if (name == "TriggerMode") {
            *value = triggered_ ? "On" : "Off";
        } else if (name == "TriggerSource") {
            *value = software_ ? "Software" : "Line1";
        } else if (name == "ExposureTime") {
            *value = std::to_string(exposure_us_);
        } else if (name == "Gain") {
            *value = formatDecimal(gain_db_);
        } else if (name == "ExposureAuto") {
            *value = exposure_auto_;
        } else if (name == "GainAuto") {
            *value = gain_auto_;
        } else if (name == "SceneLight") {
            *value = real_light_ ? "Real" : "Fixed";
        } else {
            return {oi::StatusCode::kNotFound, "the test pattern camera has no feature " + name};
        }
        return oi::Status::Ok();
    }

    oi::Status getFeatureRange(const std::string& name, oi::CameraFeatureRange* out) override {
        if (name == "Width" || name == "Height") {
            *out = {kMinSide, kMaxSide, 1.0, ""};
        } else if (name == "AcquisitionFrameRate") {
            *out = {kMinRate, kMaxRate, 0.0, "Hz"};
        } else if (name == "ExposureTime") {
            *out = {1.0, kMaxExposureUs, 1.0, "us"};
        } else if (name == "Gain") {
            *out = {0.0, kMaxGainDb, 0.0, "dB"};
        } else {
            std::string value;
            const oi::Status st = getFeature(name, &value);
            if (!st.ok()) return st;
            return {oi::StatusCode::kInvalidArgument, name + " is not a number"};
        }
        return oi::Status::Ok();
    }

    oi::Status executeCommand(const std::string& name) override {
        if (name != "TriggerSoftware") {
            return {oi::StatusCode::kNotFound, "the test pattern camera has no command " + name};
        }
        // 没在采集或者没设成软件触发时，真相机也是收下命令、不出图。
        if (started_ && triggered_ && software_) {
            shots_.push_back(Clock::now() + std::chrono::microseconds(exposure_us_));
        }
        return oi::Status::Ok();
    }

    oi::Status start() override {
        if (started_) return {oi::StatusCode::kFailedPrecondition, "acquisition already started"};
        makeBackground();
        started_ = true;
        frames_ = 0;
        shots_.clear();
        epoch_ = Clock::now();  // 相机时间戳从这里算起
        rebase(epoch_);
        return oi::Status::Ok();
    }

    oi::Status stop() override {
        started_ = false;
        return oi::Status::Ok();
    }

    oi::Status grab(int timeout_ms, oi::Frame* out) override {
        if (!started_) return {oi::StatusCode::kFailedPrecondition, "acquisition not started"};
        if (out == nullptr) return {oi::StatusCode::kInvalidArgument, "out is null"};
        const std::uint64_t next = frames_ + 1;
        const Clock::time_point now = Clock::now();
        const std::chrono::milliseconds timeout(timeout_ms < 0 ? 0 : timeout_ms);
        Clock::time_point due = triggered_ && !shots_.empty() ? shots_.front() : dueTime(next);
        if (triggered_) {
            if (shots_.empty() || due - now > timeout) {
                std::this_thread::sleep_for(timeout);
                return {oi::StatusCode::kDeadlineExceeded, "no trigger within the timeout"};
            }
            std::this_thread::sleep_until(due);
            shots_.pop_front();
        } else if (due > now) {
            if (due - now > timeout) {
                std::this_thread::sleep_for(timeout);
                return {oi::StatusCode::kDeadlineExceeded, "no frame within the timeout"};
            }
            std::this_thread::sleep_until(due);
        } else if (now - due >= std::chrono::duration<double>(1.0 / rate_)) {
            // 晚了一帧以上：这一帧马上给，后面的从现在起重新按帧率算。
            rebase(now);
            due = now;
        }
        frames_ = next;
        if (exposure_auto_ != "Off" && exposure_us_ != kAutoExposureUs) {
            const int left = kAutoExposureUs - exposure_us_;
            exposure_us_ += left / 2 != 0 ? left / 2 : left;
            makeBackground();
        }
        out->frame_id = next;
        out->device_timestamp = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(due - epoch_).count());
        out->image = render(next);
        out->image.camera_id = info_.id;
        out->image.timestamp_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
                .count();
        return oi::Status::Ok();
    }

private:
    int channels() const { return format_ == Format::kBgr8 ? 3 : 1; }
    oi::PixelDepth depth() const {
        return format_ == Format::kMono16 ? oi::PixelDepth::kU16 : oi::PixelDepth::kU8;
    }

    // 第 index 帧（从 1 起）到点的时间。帧率改过以后从改的那一刻重新起算。
    Clock::time_point dueTime(std::uint64_t index) const {
        const double sec = static_cast<double>(index - base_index_) / rate_;
        return base_time_ +
               std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(sec));
    }

    // 下一帧在 now 到点，之后按帧率算。
    void rebase(Clock::time_point now) {
        base_index_ = frames_ + 1;
        base_time_ = now;
    }

    // 灰度值（20~80）：暗的渐变加网格线。
    std::uint8_t backgroundAt(int x, int y) const {
        if (x % kGridSpacing == 0 || y % kGridSpacing == 0) return kGridLevel;
        const int sum = x + y;
        return static_cast<std::uint8_t>(20 + 50 * sum / (width_ + height_));
    }

    void makeBackground() {
        const std::size_t sample = oi::Image::bytesPerSample(depth());
        row_bytes_ = static_cast<std::size_t>(width_) * channels() * sample;
        background_.assign(row_bytes_ * static_cast<std::size_t>(height_), 0);
        for (int y = 0; y < height_; ++y) {
            std::uint8_t* row = background_.data() + row_bytes_ * static_cast<std::size_t>(y);
            for (int x = 0; x < width_; ++x) writePixel(row, x, backgroundAt(x, y), false);
        }
    }

    // 平时亮度为 v 的地方，在现在的曝光和增益下是多亮，最多 top。
    double exposed(double v, double top) const {
        if (!real_light_) return v;
        const double gain = std::pow(10.0, gain_db_ / 20.0);
        return std::min(top, std::floor(v * gain * exposure_us_ / kNormalExposureUs + 0.5));
    }
    std::uint8_t exposed8(int v) const { return static_cast<std::uint8_t>(exposed(v, 255.0)); }

    // 写一个像素：灰度值 v 换成当前像素格式。彩色时背景偏蓝、亮块是黄色（B、G、R 的顺序）。
    void writePixel(std::uint8_t* row, int x, std::uint8_t v, bool block) const {
        switch (format_) {
            case Format::kMono8:
                row[x] = exposed8(v);
                break;
            case Format::kMono16: {
                // 最亮是 65520，同左移到高位的 12 位相机。
                const std::uint16_t s = static_cast<std::uint16_t>(exposed(v * 256.0, 65520.0));
                std::memcpy(row + static_cast<std::size_t>(x) * 2, &s, sizeof(s));
                break;
            }
            case Format::kBgr8: {
                std::uint8_t* p = row + static_cast<std::size_t>(x) * 3;
                p[0] = exposed8(block ? 40 : v);
                p[1] = exposed8(v);
                p[2] = exposed8(block ? 255 : v / 2);
                break;
            }
        }
    }

    oi::Image render(std::uint64_t index) const {
        oi::Image image = oi::Image::allocate(width_, height_, channels(), depth());
        for (int y = 0; y < height_; ++y) {
            std::memcpy(image.data.get() + image.stride * static_cast<std::size_t>(y),
                        background_.data() + row_bytes_ * static_cast<std::size_t>(y), row_bytes_);
        }
        const int side = index % kBigEvery == 0 ? kBigBlockSide : kBlockSide;
        const std::uint64_t span = static_cast<std::uint64_t>(width_ - side + 1);
        const int bx = static_cast<int>(((index - 1) * kStep) % span);
        const int by = (height_ - side) / 2;
        for (int y = by; y < by + side; ++y) {
            std::uint8_t* row = image.data.get() + image.stride * static_cast<std::size_t>(y);
            for (int x = bx; x < bx + side; ++x) writePixel(row, x, kBlockLevel, true);
        }
        return image;
    }

    oi::CameraDeviceInfo info_;
    int width_ = 640;
    int height_ = 480;
    Format format_ = Format::kMono8;
    double rate_ = 10.0;
    bool triggered_ = false;  // TriggerMode
    bool software_ = true;    // TriggerSource
    int exposure_us_ = kNormalExposureUs;
    double gain_db_ = 0.0;
    bool real_light_ = false;  // SceneLight
    std::string exposure_auto_ = "Off";
    std::string gain_auto_ = "Off";
    std::deque<Clock::time_point> shots_;  // 触发过、还没取走的帧各什么时候到
    bool started_ = false;
    std::uint64_t frames_ = 0;  // 已经交出的最后一帧的帧号
    std::uint64_t base_index_ = 1;
    Clock::time_point base_time_{};
    Clock::time_point epoch_{};
    std::size_t row_bytes_ = 0;
    std::vector<std::uint8_t> background_;
};

class PatternDriver final : public oi::ICameraDriver {
public:
    oi::CameraDriverInfo info() const override {
        oi::CameraDriverInfo info;
        info.name = "acquire.test_pattern";
        info.version = "0.1.0";
        info.license = "Apache-2.0";
        info.summary = "Synthetic test pattern cameras for tests and demos, no hardware needed";
        return info;
    }

    bool available() const override { return true; }

    oi::Status enumerate(std::vector<oi::CameraDeviceInfo>* out) override {
        out->clear();
        for (int n = 1; n <= kListedCameras; ++n) out->push_back(deviceInfo(n));
        return oi::Status::Ok();
    }

    oi::Status open(const oi::CameraOpenSpec& spec, std::unique_ptr<oi::ICamera>* out) override {
        if (spec.buffer_count < 0) {
            return {oi::StatusCode::kInvalidArgument, "buffer_count must not be negative"};
        }
        for (const auto& option : spec.options) {
            if (option.first.compare(0, 13, "test_pattern.") == 0) {
                return {oi::StatusCode::kInvalidArgument, "unknown option " + option.first};
            }
        }
        const int number = cameraNumber(spec.id);
        if (number == 0) {
            return {oi::StatusCode::kNotFound,
                    "no test pattern camera " + spec.id + " (use pattern-1 to pattern-64)"};
        }
        std::lock_guard<std::mutex> lock(g_open_mutex);
        if (!g_open_ids.insert(spec.id).second) {
            return {oi::StatusCode::kUnavailable, "camera " + spec.id + " is already open"};
        }
        *out = std::make_unique<PatternCamera>(deviceInfo(number));
        return oi::Status::Ok();
    }
};

std::unique_ptr<oi::ICameraDriver> createDriver() { return std::make_unique<PatternDriver>(); }

}  // namespace

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* r, oi::Status* s) {
    if (r == nullptr || s == nullptr) return;
    *s = r->addCameraDriver(&createDriver);
}
