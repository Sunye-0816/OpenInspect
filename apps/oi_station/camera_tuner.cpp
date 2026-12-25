// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "camera_tuner.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

#include "camera_grab_utils.h"
#include "secure_random.h"
#include "station_log.h"

namespace oi {
namespace station {

namespace {

// 依次找，用第一个有的（3.31）。后面的是老的网口相机用的名字。
constexpr const char* kExposureNames[] = {"ExposureTime", "ExposureTimeAbs", "ExposureTimeRaw"};
constexpr const char* kGainNames[] = {"Gain", "GainAbs", "GainRaw"};
constexpr const char* kTriggerSelectors[] = {"AcquisitionStart", "FrameBurstStart", "FrameStart"};
constexpr char kAutoOff[] = "Off";

// 等图时每次最多等这么久，放开相机的请求来了很快就停。
constexpr int kGrabSliceMs = 20;
// 等图的时间是曝光加上工位的 grab_timeout_ms，至少加这么多。
constexpr int kMinGrabTimeoutMs = 3000;
// 拍以前最多丢这么多张旧图。相机不理软件触发、一直出图时也不会丢个没完。
constexpr int kMaxStaleFrames = 256;

// 相机没有这个特性，或者现在读不出来（例如曝光由触发信号的宽度决定），当作没有这一项。
bool isMissing(const Status& st) {
    return st.code() == StatusCode::kNotFound || st.code() == StatusCode::kFailedPrecondition ||
           st.code() == StatusCode::kInvalidArgument;
}

// 特性现在的值。nlohmann/json 解析数字不受 locale 影响。
Status readNumber(ICamera& camera, const std::string& name, double* out) {
    std::string text;
    const Status st = camera.getFeature(name, &text);
    if (!st.ok()) return st;
    const Json value = Json::parse(text, nullptr, false);
    if (!value.is_number()) {
        return {StatusCode::kInvalidArgument, name + " is not a number: '" + text + "'"};
    }
    *out = value.get<double>();
    return Status::Ok();
}

// 整数写成不带小数点的：整数特性不收 "5000.0"。
std::string numberText(double value) {
    if (value == std::floor(value) && std::fabs(value) < 1e15) {
        return std::to_string(static_cast<std::int64_t>(value));
    }
    return dumpJson(Json(value));
}

// 按步长取最近的，不超出范围。
double snapToRange(double value, const CameraFeatureRange& range) {
    if (range.step > 0.0) {
        const double origin = std::isfinite(range.min) ? range.min : 0.0;
        value = origin + std::round((value - origin) / range.step) * range.step;
        if (value > range.max) value -= range.step;
    }
    return std::min(std::max(value, range.min), range.max);
}

std::string rangeText(const CameraFeatureRange& range) {
    if (!std::isfinite(range.min)) return "at most " + numberText(range.max);
    if (!std::isfinite(range.max)) return "at least " + numberText(range.min);
    return "between " + numberText(range.min) + " and " + numberText(range.max);
}

Json limitJson(double value) { return std::isfinite(value) ? Json(value) : Json(nullptr); }

template <typename T>
Brightness measure(const Image& image, T brightest, double full) {
    const int colors = image.channels == 4 ? 3 : image.channels;  // 第 4 个通道是透明度
    const std::size_t width = static_cast<std::size_t>(image.width);
    double sum = 0.0;
    std::uint64_t saturated = 0;
    for (int y = 0; y < image.height; ++y) {
        const T* p = reinterpret_cast<const T*>(image.data.get() +
                                                static_cast<std::size_t>(y) * image.stride);
        double row = 0.0;
        for (std::size_t x = 0; x < width; ++x, p += image.channels) {
            bool full_scale = false;
            for (int c = 0; c < colors; ++c) {
                row += static_cast<double>(p[c]);
                full_scale = full_scale || p[c] >= brightest;
            }
            if (full_scale) ++saturated;
        }
        sum += row;
    }
    const double pixels = static_cast<double>(width) * image.height;
    return {sum / (pixels * colors * full), static_cast<double>(saturated) / pixels};
}

}  // namespace

Brightness measureBrightness(const Image& image) {
    if (image.empty() || image.channels < 1) return {};
    switch (image.depth) {
        case PixelDepth::kU8:
            return measure<std::uint8_t>(image, 255, 255.0);
        case PixelDepth::kU16:
            // 相机的 10、12 位数值左移到高位，最亮的是 65472、65520。
            return measure<std::uint16_t>(image, 65472, 65535.0);
        case PixelDepth::kF32:
            return measure<float>(image, 1.0F, 1.0);
    }
    return {};
}

struct CameraTuner::Session {
    std::string id;
    std::string station;
    std::string input;  // 几台相机的工位才有
    int grab_timeout_ms = 0;
    std::unique_ptr<ICamera> camera;
    Item exposure{"exposure", "", ""};
    Item gain{"gain", "", ""};
    SavedItem saved_exposure;
    SavedItem saved_gain;
    std::string saved_selector;
    std::vector<SavedTrigger> saved_triggers;
    Clock::time_point last_used{};

    template <std::size_t N>
    Status findItem(const char* const (&names)[N], const char* auto_name, Item* item,
                    SavedItem* saved);
    Status saveItem(const Item& item, SavedItem* saved);
    Status restoreItem(const Item& item, const SavedItem& saved);
    void saveTriggers();
    // 改回调之前的样子。相机已经断开时没有办法，只记日志。
    void restore();
    // 曝光或者增益现在的范围。驱动不会取范围时不限。
    Status range(const Item& item, CameraFeatureRange* out);
    Status itemJson(const Item& item, Json* out);
    Status setItem(const Item& item, double value);
};

template <std::size_t N>
Status CameraTuner::Session::findItem(const char* const (&names)[N], const char* auto_name,
                                      Item* item, SavedItem* saved) {
    for (const char* name : names) {
        double value = 0.0;
        const Status st = readNumber(*camera, name, &value);
        if (isMissing(st)) continue;
        if (!st.ok()) return st;
        item->feature = name;
        std::string mode;
        const Status auto_status = camera->getFeature(auto_name, &mode);
        if (auto_status.ok()) {
            item->auto_feature = auto_name;
        } else if (!isMissing(auto_status)) {
            return auto_status;
        }
        return saveItem(*item, saved);
    }
    return Status::Ok();
}

Status CameraTuner::Session::saveItem(const Item& item, SavedItem* saved) {
    if (item.feature.empty()) return Status::Ok();
    const Status st = camera->getFeature(item.feature, &saved->value);
    if (!st.ok() || item.auto_feature.empty()) return st;
    return camera->getFeature(item.auto_feature, &saved->auto_mode);
}

Status CameraTuner::Session::restoreItem(const Item& item, const SavedItem& saved) {
    if (item.feature.empty()) return Status::Ok();
    SavedItem current;
    Status st = saveItem(item, &current);
    if (!st.ok()) return st;
    const bool is_auto = !saved.auto_mode.empty() && saved.auto_mode != kAutoOff;
    if (current.auto_mode != saved.auto_mode) {
        st = camera->setFeature(item.auto_feature, saved.auto_mode);
        if (!st.ok()) return st;
    }
    // 自动的时候值由相机定。
    if (is_auto || current.value == saved.value) return st;
    return camera->setFeature(item.feature, saved.value);
}

void CameraTuner::Session::saveTriggers() {
    const auto save = [this](const std::string& selector) {
        SavedTrigger trigger;
        trigger.selector = selector;
        if (!camera->getFeature("TriggerMode", &trigger.mode).ok()) trigger.mode.clear();
        if (!camera->getFeature("TriggerSource", &trigger.source).ok()) trigger.source.clear();
        saved_triggers.push_back(std::move(trigger));
    };
    if (!camera->getFeature("TriggerSelector", &saved_selector).ok()) {
        saved_selector.clear();
        save("");
        return;
    }
    save(saved_selector);
    for (const char* selector : kTriggerSelectors) {
        if (selector == saved_selector) continue;
        if (camera->setFeature("TriggerSelector", selector).ok()) save(selector);
    }
    (void)camera->setFeature("TriggerSelector", saved_selector);
}

void CameraTuner::Session::restore() {
    Status first;
    const auto keep = [&first](const Status& st) {
        if (first.ok() && !st.ok()) first = st;
    };
    keep(camera->stop());
    keep(restoreItem(exposure, saved_exposure));
    keep(restoreItem(gain, saved_gain));
    for (const SavedTrigger& trigger : saved_triggers) {
        if (!trigger.selector.empty()) {
            keep(camera->setFeature("TriggerSelector", trigger.selector));
        }
        // 先改信号从哪来再开触发，不会用着程序的信号开起来。
        if (!trigger.source.empty()) keep(camera->setFeature("TriggerSource", trigger.source));
        if (!trigger.mode.empty()) keep(camera->setFeature("TriggerMode", trigger.mode));
    }
    if (!saved_selector.empty()) keep(camera->setFeature("TriggerSelector", saved_selector));
    if (!first.ok()) {
        logError("[oi_station] station '" + station +
                 "': cannot put the camera back as it was before tuning: " + first.message());
    }
}

Status CameraTuner::Session::range(const Item& item, CameraFeatureRange* out) {
    const Status st = camera->getFeatureRange(item.feature, out);
    if (st.code() != StatusCode::kFailedPrecondition) return st;
    *out = {};
    out->min = -std::numeric_limits<double>::infinity();
    out->max = std::numeric_limits<double>::infinity();
    return Status::Ok();
}

Status CameraTuner::Session::itemJson(const Item& item, Json* out) {
    *out = nullptr;
    if (item.feature.empty()) return Status::Ok();
    double value = 0.0;
    Status st = readNumber(*camera, item.feature, &value);
    CameraFeatureRange limits;
    if (st.ok()) st = range(item, &limits);
    std::string mode;
    if (st.ok() && !item.auto_feature.empty()) st = camera->getFeature(item.auto_feature, &mode);
    if (!st.ok()) return st;
    Json j;
    j["feature"] = item.feature;
    j["value"] = value;
    j["min"] = limitJson(limits.min);
    j["max"] = limitJson(limits.max);
    j["step"] = limits.step;
    j["unit"] = limits.unit;
    j["auto_feature"] = item.auto_feature.empty() ? Json(nullptr) : Json(item.auto_feature);
    j["auto"] = item.auto_feature.empty() ? Json(nullptr) : Json(mode);
    *out = std::move(j);
    return Status::Ok();
}

Status CameraTuner::Session::setItem(const Item& item, double value) {
    Status st;
    if (!item.auto_feature.empty()) {
        std::string mode;
        st = camera->getFeature(item.auto_feature, &mode);
        if (st.ok() && mode != kAutoOff) st = camera->setFeature(item.auto_feature, kAutoOff);
        if (!st.ok()) return st;
    }
    // 关掉自动、改了另一项以后范围可能变了，按现在的来。
    CameraFeatureRange limits;
    st = range(item, &limits);
    if (!st.ok()) return st;
    return camera->setFeature(item.feature, numberText(snapToRange(value, limits)));
}

CameraTuner::CameraTuner(const Registry& registry, std::mutex& plugin_mutex,
                         std::chrono::milliseconds idle)
    : registry_(registry), plugin_mutex_(plugin_mutex), idle_(idle) {}

CameraTuner::~CameraTuner() { shutdown(); }

template <typename Action>
void CameraTuner::interrupt(Action action) {
    interrupts_.fetch_add(1);
    std::lock_guard<std::mutex> lock(camera_mutex_);
    interrupts_.fetch_sub(1);
    action();
}

void CameraTuner::release() {
    if (!session_) return;
    session_->restore();
    drop();
}

void CameraTuner::drop() {
    session_.reset();
    std::lock_guard<std::mutex> info(info_mutex_);
    current_id_.clear();
    owner_.clear();
}

void CameraTuner::close(const std::string& id) {
    {
        std::lock_guard<std::mutex> info(info_mutex_);
        if (id.empty() || id != current_id_) return;
    }
    interrupt([this, &id] {
        if (session_ && session_->id == id) release();
    });
}

void CameraTuner::closeAny() {
    interrupt([this] { release(); });
}

void CameraTuner::shutdown() {
    interrupt([this] {
        shut_down_ = true;
        release();
    });
}

void CameraTuner::sweep() {
    std::unique_lock<std::mutex> lock(camera_mutex_, std::try_to_lock);
    if (lock.owns_lock() && session_ && Clock::now() - session_->last_used >= idle_) release();
}

Status CameraTuner::find(const std::string& id, std::string* reason) {
    if (session_ && session_->id == id) return Status::Ok();
    *reason = "tune_gone";
    return {StatusCode::kNotFound, "the camera has been released, open it again"};
}

Status CameraTuner::lost(const Status& st, std::string* reason) {
    if (st.code() != StatusCode::kUnavailable) return st;
    // 相机不答话了，改不回去，直接关掉。
    const std::string station = session_->station;
    drop();
    *reason = "camera_lost";
    return {StatusCode::kUnavailable,
            "the camera of station '" + station + "' was lost: " + st.message()};
}

Status CameraTuner::prepare(const StationCamera& config) {
    Session& s = *session_;
    ICamera& camera = *s.camera;
    // 和开始运行一样，按顺序设工位文件里的参数。
    bool user_set_selector = false;
    for (const StationFeature& feature : config.features) {
        const Status st = camera.setFeature(feature.name, feature.value);
        if (!st.ok()) {
            return {st.code(),
                    "setFeature(" + feature.name + "=" + feature.value + "): " + st.message()};
        }
        if (feature.name == "TriggerSelector") user_set_selector = true;
    }
    Status st = s.findItem(kExposureNames, "ExposureAuto", &s.exposure, &s.saved_exposure);
    if (st.ok()) st = s.findItem(kGainNames, "GainAuto", &s.gain, &s.saved_gain);
    if (!st.ok()) return st;
    s.saveTriggers();
    st = cli::configureSoftwareTrigger(camera, user_set_selector, false, false);
    if (!st.ok()) {
        return {st.code(), "cannot set the camera to software trigger: " + st.message()};
    }
    return camera.start();
}

Status CameraTuner::sessionJson(Json* out) {
    Json exposure;
    Json gain;
    Status st = session_->itemJson(session_->exposure, &exposure);
    if (st.ok()) st = session_->itemJson(session_->gain, &gain);
    if (!st.ok()) return st;
    Json j;
    j["id"] = session_->id;
    j["station"] = session_->station;
    if (!session_->input.empty()) j["input"] = session_->input;
    j["idle_sec"] = std::chrono::duration_cast<std::chrono::seconds>(idle_).count();
    j["exposure"] = std::move(exposure);
    j["gain"] = std::move(gain);
    *out = std::move(j);
    return Status::Ok();
}

Status CameraTuner::open(const StationConfig& config, std::size_t index, const std::string& owner,
                         const std::string& user, Json* out, std::string* reason) {
    {
        std::lock_guard<std::mutex> info(info_mutex_);
        if (!current_id_.empty() && owner_ != owner) {
            *reason = "busy";
            return {StatusCode::kFailedPrecondition,
                    "'" + user_ + "' is tuning the camera of station '" + station_ + "'"};
        }
    }
    closeAny();

    std::lock_guard<std::mutex> lock(camera_mutex_);
    if (shut_down_) return {StatusCode::kUnavailable, "the service is stopping"};
    const StationCamera& camera = config.cameras[index];
    auto session = std::make_unique<Session>();
    session->station = config.id;
    if (config.cameras.size() > 1) session->input = camera.input;
    session->grab_timeout_ms = config.grab_timeout_ms;
    Status st = secureRandomHex(16, &session->id);
    if (st.ok()) {
        std::lock_guard<std::mutex> plugins(plugin_mutex_);
        std::unique_ptr<ICameraDriver> driver;
        st = registry_.createCameraDriver(camera.driver, &driver);
        if (st.ok()) st = driver->open(camera.open, &session->camera);
    }
    const std::string prefix = "station '" + config.id + "': ";
    if (!st.ok()) return {st.code(), prefix + st.message()};
    session_ = std::move(session);
    st = prepare(camera);
    if (st.ok()) st = sessionJson(out);
    if (!st.ok()) {
        // 相机不答话时改不回去，不用再等它。
        if (st.code() == StatusCode::kUnavailable) {
            drop();
        } else {
            release();
        }
        return {st.code(), prefix + st.message()};
    }
    session_->last_used = Clock::now();
    std::lock_guard<std::mutex> info(info_mutex_);
    current_id_ = session_->id;
    owner_ = owner;
    user_ = user;
    station_ = config.id;
    return Status::Ok();
}

Status CameraTuner::set(const std::string& id, std::optional<double> exposure,
                        std::optional<double> gain, Json* out, std::string* reason) {
    std::lock_guard<std::mutex> lock(camera_mutex_);
    Status st = find(id, reason);
    if (!st.ok()) return st;
    Session& s = *session_;
    s.last_used = Clock::now();
    const std::pair<const Item*, std::optional<double>> wanted[] = {{&s.exposure, exposure},
                                                                    {&s.gain, gain}};
    // 先都查一遍，有一个不行就都不改。
    for (const auto& [item, value] : wanted) {
        if (!value) continue;
        if (item->feature.empty()) {
            return {StatusCode::kInvalidArgument,
                    std::string("the camera has no ") + item->label + " to set"};
        }
        CameraFeatureRange limits;
        st = s.range(*item, &limits);
        if (!st.ok()) return lost(st, reason);
        if (*value < limits.min || *value > limits.max) {
            return {StatusCode::kInvalidArgument,
                    std::string(item->label) + " must be " + rangeText(limits)};
        }
    }
    SavedItem before_exposure;
    SavedItem before_gain;
    st = s.saveItem(s.exposure, &before_exposure);
    if (st.ok()) st = s.saveItem(s.gain, &before_gain);
    for (const auto& [item, value] : wanted) {
        if (st.ok() && value) st = s.setItem(*item, *value);
    }
    if (st.ok()) st = sessionJson(out);
    if (!st.ok()) {
        if (st.code() != StatusCode::kUnavailable) {
            (void)s.restoreItem(s.exposure, before_exposure);
            (void)s.restoreItem(s.gain, before_gain);
        }
        return lost(st, reason);
    }
    s.last_used = Clock::now();
    return st;
}

Status CameraTuner::shoot(const std::string& id, TuneShot* out, std::string* reason) {
    std::lock_guard<std::mutex> lock(camera_mutex_);
    Status st = find(id, reason);
    if (!st.ok()) return st;
    Session& s = *session_;
    s.last_used = Clock::now();
    ICamera& camera = *s.camera;

    // 相机没有这一项、现在读不出来时没有值。
    const auto read = [&camera](const Item& item, std::optional<double>* value) {
        value->reset();
        double number = 0.0;
        const Status result =
            item.feature.empty() ? Status::Ok() : readNumber(camera, item.feature, &number);
        if (!item.feature.empty() && result.ok()) *value = number;
        return isMissing(result) ? Status::Ok() : result;
    };
    st = read(s.exposure, &out->exposure);
    if (!st.ok()) return lost(st, reason);

    // 上次没等到的图可能后来才到。
    Frame frame;
    for (int i = 0; i < kMaxStaleFrames && st.ok(); ++i) st = camera.grab(0, &frame);
    if (!st.ok() && st.code() != StatusCode::kDeadlineExceeded) {
        return lost({StatusCode::kUnavailable, st.message()}, reason);
    }
    st = camera.executeCommand("TriggerSoftware");
    if (!st.ok()) {
        return lost({StatusCode::kUnavailable, "TriggerSoftware failed: " + st.message()}, reason);
    }
    // ExposureTimeRaw 的单位不一定是微秒，多出来的部分由后面加的时间盖住。
    const auto timeout =
        std::chrono::milliseconds(std::max(s.grab_timeout_ms, kMinGrabTimeoutMs)) +
        std::chrono::milliseconds(static_cast<std::int64_t>(out->exposure.value_or(0.0) / 1000.0));
    const Clock::time_point deadline = Clock::now() + timeout;
    do {
        if (interrupts_.load() > 0) {
            *reason = "tune_gone";
            return {StatusCode::kNotFound, "the camera is being released"};
        }
        st = camera.grab(kGrabSliceMs, &frame);
    } while (st.code() == StatusCode::kDeadlineExceeded && Clock::now() < deadline);
    s.last_used = Clock::now();
    if (st.code() == StatusCode::kDeadlineExceeded) {
        *reason = "no_image";
        return {StatusCode::kDeadlineExceeded,
                "no image arrived within " + std::to_string(timeout.count()) + " ms"};
    }
    if (!st.ok()) return lost({StatusCode::kUnavailable, st.message()}, reason);
    st = read(s.exposure, &out->exposure);
    if (st.ok()) st = read(s.gain, &out->gain);
    if (!st.ok()) return lost(st, reason);
    out->station = s.station;
    out->input = s.input;
    out->image = std::move(frame.image);
    return Status::Ok();
}

}  // namespace station
}  // namespace oi
