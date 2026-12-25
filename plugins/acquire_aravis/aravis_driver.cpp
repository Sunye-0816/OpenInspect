// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 相机驱动插件（acquire.aravis）：用 Aravis 0.8 直连 GigE Vision 和 USB3 Vision 相机
// （测试与演示支持 Aravis 内置的模拟相机 Fake_*）。macOS 上编译的 Aravis 不带 USB3 Vision。
#include <arv.h>

#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "oi/camera.h"
#include "oi/plugin_api.h"
#include "pixel_convert.h"
#include "usb_cameras.h"

namespace oi {
namespace acquire_aravis {
namespace {

constexpr char kDriverName[] = "acquire.aravis";
constexpr char kDriverVersion[] = "0.3.0";
constexpr char kDriverLicense[] =
    "Apache-2.0 AND LGPL-2.0-or-later AND LGPL-2.1-or-later AND LGPL-2.1-only AND MIT AND "
    "BSD-3-Clause AND Zlib";
constexpr char kDriverSummary[] =
    "Aravis camera driver for "
#if ARAVIS_HAS_USB
    "GigE Vision and USB3 Vision cameras"
#else
    "GigE Vision cameras (built without USB3 Vision)"
#endif
    "; device_timestamp is in nanoseconds";
constexpr char kOptionPrefix[] = "aravis.";
constexpr char kFakePrefix[] = "Fake_";
constexpr int kDefaultBufferCount = 8;
// USB 相机等不到图时，每隔这么久问一次相机还在不在。
constexpr std::chrono::seconds kUsbAliveCheckInterval{1};

// Aravis 的设备列表和接口开关（arv_enable_interface / arv_update_device_list /
// arv_get_n_devices / arv_get_device_* / arv_open_device）操作进程内全局状态，
// 统一用一把全局互斥锁保护，保证多驱动实例与多线程调用安全。
std::mutex& aravisGlobalMutex() {
    static std::mutex mutex;
    return mutex;
}

std::string safeStr(const char* s) { return s != nullptr ? std::string(s) : std::string(); }

std::string takeGErrorMessage(GError** error, const std::string& fallback) {
    if (error == nullptr || *error == nullptr) return fallback;
    struct GErrorGuard {
        GError** err;
        ~GErrorGuard() { g_clear_error(err); }
    } guard{error};
    std::string msg = safeStr((*error)->message);
    return msg.empty() ? fallback : msg;
}

Status mapOpenError(GError** error, const std::string& id) {
    StatusCode code = StatusCode::kUnavailable;
    if (error != nullptr && *error != nullptr && (*error)->domain == ARV_DEVICE_ERROR &&
        (*error)->code == ARV_DEVICE_ERROR_NOT_FOUND) {
        code = StatusCode::kNotFound;
    }
    const std::string detail = takeGErrorMessage(error, "failed to open camera");
    return {code, "camera '" + id + "': " + detail};
}

Status mapAravisError(GError** error, const std::string& context, StatusCode default_code) {
    StatusCode code = default_code;
    if (error != nullptr && *error != nullptr) {
        const GQuark domain = (*error)->domain;
        const gint err_code = (*error)->code;
        if (domain == ARV_DEVICE_ERROR) {
            switch (err_code) {
                case ARV_DEVICE_ERROR_FEATURE_NOT_FOUND:
                case ARV_DEVICE_ERROR_NOT_FOUND:
                    code = StatusCode::kNotFound;
                    break;
                case ARV_DEVICE_ERROR_NOT_CONNECTED:
                case ARV_DEVICE_ERROR_NOT_CONTROLLER:
                case ARV_DEVICE_ERROR_TIMEOUT:
                case ARV_DEVICE_ERROR_TRANSFER_ERROR:
                case ARV_DEVICE_ERROR_NO_STREAM_CHANNEL:
                    code = StatusCode::kUnavailable;
                    break;
                case ARV_DEVICE_ERROR_PROTOCOL_ERROR_WRITE_PROTECT:
                case ARV_DEVICE_ERROR_PROTOCOL_ERROR_ACCESS_DENIED:
                case ARV_DEVICE_ERROR_PROTOCOL_ERROR_BUSY:
                    code = StatusCode::kFailedPrecondition;
                    break;
                case ARV_DEVICE_ERROR_WRONG_FEATURE:
                case ARV_DEVICE_ERROR_INVALID_PARAMETER:
                case ARV_DEVICE_ERROR_PROTOCOL_ERROR_INVALID_PARAMETER:
                case ARV_DEVICE_ERROR_PROTOCOL_ERROR_BAD_ALIGNMENT:
                    code = StatusCode::kInvalidArgument;
                    break;
                default:
                    break;
            }
        } else if (domain == ARV_GC_ERROR) {
            switch (err_code) {
                case ARV_GC_ERROR_NODE_NOT_FOUND:
                    code = StatusCode::kNotFound;
                    break;
                case ARV_GC_ERROR_READ_ONLY:
                    code = StatusCode::kFailedPrecondition;
                    break;
                case ARV_GC_ERROR_OUT_OF_RANGE:
                case ARV_GC_ERROR_ENUM_ENTRY_NOT_FOUND:
                case ARV_GC_ERROR_INVALID_LENGTH:
                case ARV_GC_ERROR_INVALID_SYNTAX:
                case ARV_GC_ERROR_INVALID_PVALUE:
                case ARV_GC_ERROR_INVALID_BIT_RANGE:
                case ARV_GC_ERROR_SET_FROM_STRING_UNDEFINED:
                case ARV_GC_ERROR_GET_AS_STRING_UNDEFINED:
                    code = StatusCode::kInvalidArgument;
                    break;
                default:
                    break;
            }
        }
    }
    const std::string detail = takeGErrorMessage(error, "Aravis error");
    return {code, context + ": " + detail};
}

// 严格按十进制解析 64 位有符号整数，不受系统区域设置影响，不接受空白或十六进制前缀。
bool parseDecimalInt64(const std::string& s, std::int64_t* out) {
    if (s.empty()) return false;
    std::int64_t value = 0;
    const char* begin = s.data();
    const char* end = begin + s.size();
    const auto res = std::from_chars(begin, end, value, 10);
    if (res.ec != std::errc{} || res.ptr != end) return false;
    *out = value;
    return true;
}

// 严格按十进制解析有限浮点数，不受系统区域设置影响。
bool parseDecimalDouble(const std::string& s, double* out) {
    if (s.empty()) return false;
    for (unsigned char ch : s) {
        if (std::isspace(ch) || ch == 'x' || ch == 'X') return false;
    }
    errno = 0;
    char* end = nullptr;
    const double value = g_ascii_strtod(s.c_str(), &end);
    if (errno != 0 || end != s.c_str() + s.size() || !std::isfinite(value)) return false;
    *out = value;
    return true;
}

// 按与区域设置无关的小数点格式输出浮点数，保证按原样读回相等（先试 %.15g，不等再试 %.17g）。
std::string formatRoundTripDouble(double value) {
    if (value == 0.0) value = 0.0;  // 消除 -0.0
    char buf[G_ASCII_DTOSTR_BUF_SIZE];
    g_ascii_formatd(buf, sizeof(buf), "%.15g", value);
    if (std::isfinite(value)) {
        char* end = nullptr;
        const double parsed = g_ascii_strtod(buf, &end);
        if (end != buf && parsed == value) return std::string(buf);
        g_ascii_formatd(buf, sizeof(buf), "%.17g", value);
    }
    return std::string(buf);
}

constexpr double kInfinity = std::numeric_limits<double>::infinity();
// 相机没写上限、下限时，Aravis 给的是 double 或者 int64 的最大、最小值。
constexpr double kUnlimited = 9.2e18;

// 取数值特性的上限、下限或者步长。相机没写、或者写的算不出来时是 undefined；相机不答话时返回错误。
template <typename Read>
Status readLimit(const std::string& name, double undefined, double* out, Read read) {
    GError* error = nullptr;
    const double value = static_cast<double>(read(&error));
    if (error != nullptr && error->domain != ARV_GC_ERROR) {
        return mapAravisError(&error, "getFeatureRange('" + name + "')", StatusCode::kUnavailable);
    }
    const bool defined = error == nullptr && std::fabs(value) < kUnlimited;  // NaN 也不算
    g_clear_error(&error);
    *out = defined ? value : undefined;
    return Status::Ok();
}

// 相机的描述文件里，这个特性自己写没写步长。
bool hasOwnStep(ArvGcNode* node) {
    for (ArvDomNode* child = arv_dom_node_get_first_child(ARV_DOM_NODE(node)); child != nullptr;
         child = arv_dom_node_get_next_sibling(child)) {
        const std::string tag = safeStr(arv_dom_node_get_node_name(child));
        if (tag == "Inc" || tag == "pInc") return true;
    }
    return false;
}

// 采集期间会改变帧尺寸或像素布局的常见 GenICam 特性名。
// 真实 GigE 相机通常通过 XML 里的 TLParamsLocked 锁定它们，但模拟相机 Fake_1 的 XML 未声明该锁；
// 驱动在采集期间统一拒绝修改这些特性，避免帧缓冲区尺寸错配。
bool isLockedDuringAcquisition(const std::string& name) {
    return name == "Width" || name == "Height" || name == "PixelFormat" || name == "OffsetX" ||
           name == "OffsetY" || name == "BinningHorizontal" || name == "BinningVertical" ||
           name == "DecimationHorizontal" || name == "DecimationVertical" || name == "PayloadSize";
}

#if ARAVIS_HAS_USB
// 打不开 USB 相机时的错误。能走到这里说明相机在、驱动也对，被占着是最常见的原因。
Status mapUsbOpenError(GError** error, const std::string& id) {
    const Status st = mapOpenError(error, id);
    if (st.message().find("LIBUSB_ERROR_BUSY") == std::string::npos &&
        st.message().find("LIBUSB_ERROR_ACCESS") == std::string::npos) {
        return st;
    }
    return {StatusCode::kUnavailable, st.message() + " (in use by another program)"};
}
#endif

std::string mapProtocolToTransport(const char* protocol) {
    if (protocol == nullptr) return "";
    if (std::strcmp(protocol, "GigEVision") == 0) return "gige";
    if (std::strcmp(protocol, "USB3Vision") == 0) return "usb3";
    if (std::strcmp(protocol, "Fake") == 0) return "sim";
    return protocol;
}

void onControlLost(ArvDevice* /*device*/, gpointer user_data) {
    auto* flag = static_cast<std::shared_ptr<std::atomic<bool>>*>(user_data);
    (*flag)->store(true, std::memory_order_release);
}

void destroyControlLostData(gpointer user_data, GClosure* /*closure*/) {
    delete static_cast<std::shared_ptr<std::atomic<bool>>*>(user_data);
}

// GObject（ArvCamera、ArvStream 等）的 RAII 删除器，防止异常路径泄漏。
struct GObjectDeleter {
    void operator()(gpointer obj) const noexcept {
        if (obj != nullptr) g_object_unref(obj);
    }
};
using ArvCameraPtr = std::unique_ptr<ArvCamera, GObjectDeleter>;
using ArvStreamPtr = std::unique_ptr<ArvStream, GObjectDeleter>;

struct GFreeDeleter {
    void operator()(char* ptr) const noexcept { g_free(ptr); }
};
using GCharPtr = std::unique_ptr<char, GFreeDeleter>;

// 把 Aravis 缓冲区记录的系统到达时间（纳秒，来自 g_get_real_time()）换算到 steady_clock，
// 避免帧在流队列里等待的时间算进主机到达时刻；若系统时间戳缺失或时钟回拨则退回 steady_now。
std::int64_t hostTimestampFromSystemNs(std::uint64_t system_ts_ns) {
    const std::int64_t steady_now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count();
    const gint64 real_now_us = g_get_real_time();
    if (system_ts_ns == 0 || real_now_us <= 0 ||
        real_now_us > std::numeric_limits<std::int64_t>::max() / 1000 ||
        system_ts_ns > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return steady_now_ns;
    }
    const std::int64_t real_now_ns = static_cast<std::int64_t>(real_now_us) * 1000;
    const std::int64_t age_ns = real_now_ns - static_cast<std::int64_t>(system_ts_ns);
    if (age_ns < 0) {
        return steady_now_ns;
    }
    return steady_now_ns - age_ns;
}

// 保证从 stream 取出的 ArvBuffer 在任何路径下都会立刻还回 stream。
struct BufferReturnGuard {
    ArvStream* stream = nullptr;
    ArvBuffer* buffer = nullptr;

    void releaseNow() {
        if (stream != nullptr && buffer != nullptr) {
            arv_stream_push_buffer(stream, buffer);
            buffer = nullptr;
        }
    }

    ~BufferReturnGuard() { releaseNow(); }
};

class AravisCamera final : public ICamera {
public:
    // usb_open 只有 USB 相机有：登记着它正开着，见 usb_cameras.h。
    AravisCamera(ArvCameraPtr camera, CameraDeviceInfo device_info,
                 std::shared_ptr<const UsbCamera> usb_open, int buffer_count,
                 std::shared_ptr<std::atomic<bool>> control_lost, gulong control_lost_handler_id)
        : usb_open_(std::move(usb_open)),
          camera_(std::move(camera)),
          device_info_(std::move(device_info)),
          buffer_count_(buffer_count),
          control_lost_(std::move(control_lost)),
          control_lost_handler_id_(control_lost_handler_id) {}

    ~AravisCamera() override {
        stop();
        if (camera_) {
            ArvDevice* dev = arv_camera_get_device(camera_.get());
            if (dev != nullptr && control_lost_handler_id_ != 0) {
                g_signal_handler_disconnect(dev, control_lost_handler_id_);
                control_lost_handler_id_ = 0;
            }
            camera_.reset();
        }
    }

    CameraDeviceInfo device() const override { return device_info_; }

    Status setFeature(const std::string& name, const std::string& value) override {
        try {
            if (name.empty()) return {StatusCode::kNotFound, "feature name is empty"};
            ArvDevice* dev = arv_camera_get_device(camera_.get());
            ArvGcNode* node = arv_device_get_feature(dev, name.c_str());
            if (node == nullptr || !ARV_IS_GC_FEATURE_NODE(node)) {
                return {StatusCode::kNotFound, "feature '" + name + "' not found"};
            }

            // 命令节点只能通过 executeCommand 调用，不接受 setFeature。
            if (ARV_IS_GC_COMMAND(node)) {
                return {StatusCode::kInvalidArgument,
                        "feature '" + name + "' is a command node; use executeCommand()"};
            }

            ArvGcFeatureNode* feature_node = ARV_GC_FEATURE_NODE(node);
            Status st = checkFeatureWritable(feature_node, name);
            if (!st.ok()) return st;

            GError* error = nullptr;
            // 注意：ArvGcEnumeration 同时实现 ArvGcInteger，必须先判断枚举再判断整数。
            if (ARV_IS_GC_ENUMERATION(node)) {
                arv_gc_enumeration_set_string_value(ARV_GC_ENUMERATION(node), value.c_str(),
                                                    &error);
                if (error != nullptr) {
                    return mapAravisError(&error, "setFeature('" + name + "')",
                                          StatusCode::kInvalidArgument);
                }
                return Status::Ok();
            }
            if (ARV_IS_GC_INTEGER(node)) {
                std::int64_t parsed = 0;
                if (!parseDecimalInt64(value, &parsed)) {
                    return {
                        StatusCode::kInvalidArgument,
                        "feature '" + name + "' expects a decimal integer, got '" + value + "'"};
                }
                arv_gc_integer_set_value(ARV_GC_INTEGER(node), static_cast<gint64>(parsed), &error);
                if (error != nullptr) {
                    return mapAravisError(&error, "setFeature('" + name + "')",
                                          StatusCode::kInvalidArgument);
                }
                return Status::Ok();
            }
            if (ARV_IS_GC_FLOAT(node)) {
                double parsed = 0.0;
                if (!parseDecimalDouble(value, &parsed)) {
                    return {StatusCode::kInvalidArgument,
                            "feature '" + name + "' expects a decimal number, got '" + value + "'"};
                }
                arv_gc_float_set_value(ARV_GC_FLOAT(node), parsed, &error);
                if (error != nullptr) {
                    return mapAravisError(&error, "setFeature('" + name + "')",
                                          StatusCode::kInvalidArgument);
                }
                return Status::Ok();
            }
            if (ARV_IS_GC_BOOLEAN(node)) {
                gboolean parsed = FALSE;
                if (value == "true") {
                    parsed = TRUE;
                } else if (value == "false") {
                    parsed = FALSE;
                } else {
                    return {StatusCode::kInvalidArgument,
                            "feature '" + name + "' expects \"true\" or \"false\", got '" + value +
                                "'"};
                }
                arv_gc_boolean_set_value(ARV_GC_BOOLEAN(node), parsed, &error);
                if (error != nullptr) {
                    return mapAravisError(&error, "setFeature('" + name + "')",
                                          StatusCode::kInvalidArgument);
                }
                return Status::Ok();
            }
            if (ARV_IS_GC_STRING(node)) {
                arv_gc_string_set_value(ARV_GC_STRING(node), value.c_str(), &error);
                if (error != nullptr) {
                    return mapAravisError(&error, "setFeature('" + name + "')",
                                          StatusCode::kInvalidArgument);
                }
                return Status::Ok();
            }

            return {StatusCode::kInvalidArgument,
                    "feature '" + name + "' has an unsupported GenICam node type"};
        } catch (const std::exception& e) {
            return {StatusCode::kInternal, e.what()};
        } catch (...) {
            return {StatusCode::kInternal, "unknown exception in setFeature()"};
        }
    }

    Status getFeature(const std::string& name, std::string* value) override {
        try {
            if (value == nullptr) {
                return {StatusCode::kInvalidArgument, "output value pointer is null"};
            }
            value->clear();
            if (name.empty()) return {StatusCode::kNotFound, "feature name is empty"};

            ArvDevice* dev = arv_camera_get_device(camera_.get());
            ArvGcNode* node = arv_device_get_feature(dev, name.c_str());
            if (node == nullptr || !ARV_IS_GC_FEATURE_NODE(node)) {
                return {StatusCode::kNotFound, "feature '" + name + "' not found"};
            }
            if (ARV_IS_GC_COMMAND(node)) {
                return {StatusCode::kInvalidArgument,
                        "feature '" + name + "' is a command node and cannot be read"};
            }

            ArvGcFeatureNode* feature_node = ARV_GC_FEATURE_NODE(node);
            Status st = checkFeatureReadable(feature_node, name);
            if (!st.ok()) return st;

            GError* error = nullptr;
            if (ARV_IS_GC_ENUMERATION(node)) {
                const char* str =
                    arv_gc_enumeration_get_string_value(ARV_GC_ENUMERATION(node), &error);
                if (error != nullptr) {
                    return mapAravisError(&error, "getFeature('" + name + "')",
                                          StatusCode::kInvalidArgument);
                }
                *value = safeStr(str);
                return Status::Ok();
            }
            if (ARV_IS_GC_INTEGER(node)) {
                const gint64 v = arv_gc_integer_get_value(ARV_GC_INTEGER(node), &error);
                if (error != nullptr) {
                    return mapAravisError(&error, "getFeature('" + name + "')",
                                          StatusCode::kInvalidArgument);
                }
                *value = std::to_string(static_cast<std::int64_t>(v));
                return Status::Ok();
            }
            if (ARV_IS_GC_FLOAT(node)) {
                const double v = arv_gc_float_get_value(ARV_GC_FLOAT(node), &error);
                if (error != nullptr) {
                    return mapAravisError(&error, "getFeature('" + name + "')",
                                          StatusCode::kInvalidArgument);
                }
                *value = formatRoundTripDouble(v);
                return Status::Ok();
            }
            if (ARV_IS_GC_BOOLEAN(node)) {
                const gboolean v = arv_gc_boolean_get_value(ARV_GC_BOOLEAN(node), &error);
                if (error != nullptr) {
                    return mapAravisError(&error, "getFeature('" + name + "')",
                                          StatusCode::kInvalidArgument);
                }
                *value = v ? "true" : "false";
                return Status::Ok();
            }
            if (ARV_IS_GC_STRING(node)) {
                const char* str = arv_gc_string_get_value(ARV_GC_STRING(node), &error);
                if (error != nullptr) {
                    return mapAravisError(&error, "getFeature('" + name + "')",
                                          StatusCode::kInvalidArgument);
                }
                *value = safeStr(str);
                return Status::Ok();
            }

            return {StatusCode::kInvalidArgument,
                    "feature '" + name + "' has an unsupported GenICam node type"};
        } catch (const std::exception& e) {
            return {StatusCode::kInternal, e.what()};
        } catch (...) {
            return {StatusCode::kInternal, "unknown exception in getFeature()"};
        }
    }

    Status getFeatureRange(const std::string& name, CameraFeatureRange* out) override {
        try {
            if (out == nullptr) return {StatusCode::kInvalidArgument, "out is null"};
            if (name.empty()) return {StatusCode::kNotFound, "feature name is empty"};
            ArvDevice* dev = arv_camera_get_device(camera_.get());
            ArvGcNode* node = arv_device_get_feature(dev, name.c_str());
            if (node == nullptr || !ARV_IS_GC_FEATURE_NODE(node)) {
                return {StatusCode::kNotFound, "feature '" + name + "' not found"};
            }
            // ArvGcEnumeration 同时实现 ArvGcInteger，要先排除枚举。
            const bool is_integer = !ARV_IS_GC_ENUMERATION(node) && ARV_IS_GC_INTEGER(node);
            if (!is_integer && !ARV_IS_GC_FLOAT(node)) {
                return {StatusCode::kInvalidArgument, "feature '" + name + "' is not a number"};
            }
            Status st = checkFeatureReadable(ARV_GC_FEATURE_NODE(node), name);
            if (!st.ok()) return st;

            CameraFeatureRange range;
            const char* unit = nullptr;
            // 步长只信这个特性自己写的：没写时 Aravis 把后面那个寄存器的步长套进换算公式，公式里有
            // 加减、对数时算出来的不对。整数至少隔 1。
            const bool has_step = hasOwnStep(node);
            range.step = is_integer ? 1.0 : 0.0;
            if (is_integer) {
                ArvGcInteger* n = ARV_GC_INTEGER(node);
                st = readLimit(name, -kInfinity, &range.min,
                               [n](GError** e) { return arv_gc_integer_get_min(n, e); });
                if (st.ok()) {
                    st = readLimit(name, kInfinity, &range.max,
                                   [n](GError** e) { return arv_gc_integer_get_max(n, e); });
                }
                if (st.ok() && has_step) {
                    st = readLimit(name, 1.0, &range.step,
                                   [n](GError** e) { return arv_gc_integer_get_inc(n, e); });
                }
                unit = arv_gc_integer_get_unit(n);
            } else {
                ArvGcFloat* n = ARV_GC_FLOAT(node);
                st = readLimit(name, -kInfinity, &range.min,
                               [n](GError** e) { return arv_gc_float_get_min(n, e); });
                if (st.ok()) {
                    st = readLimit(name, kInfinity, &range.max,
                                   [n](GError** e) { return arv_gc_float_get_max(n, e); });
                }
                if (st.ok() && has_step) {
                    st = readLimit(name, 0.0, &range.step,
                                   [n](GError** e) { return arv_gc_float_get_inc(n, e); });
                }
                unit = arv_gc_float_get_unit(n);
            }
            if (!st.ok()) return st;
            // 换算公式是递减的时候（例如寄存器里是倒数），上限、下限是反的。
            if (range.min > range.max) std::swap(range.min, range.max);
            if (!std::isfinite(range.step) || range.step <= G_MINDOUBLE) {
                range.step = is_integer ? 1.0 : 0.0;
            }
            range.unit = safeStr(unit);
            *out = std::move(range);
            return Status::Ok();
        } catch (const std::exception& e) {
            return {StatusCode::kInternal, e.what()};
        } catch (...) {
            return {StatusCode::kInternal, "unknown exception in getFeatureRange()"};
        }
    }

    Status executeCommand(const std::string& name) override {
        try {
            if (name.empty()) return {StatusCode::kNotFound, "command name is empty"};
            ArvDevice* dev = arv_camera_get_device(camera_.get());
            ArvGcNode* node = arv_device_get_feature(dev, name.c_str());
            if (node == nullptr || !ARV_IS_GC_FEATURE_NODE(node)) {
                return {StatusCode::kNotFound, "command '" + name + "' not found"};
            }
            if (!ARV_IS_GC_COMMAND(node)) {
                return {StatusCode::kInvalidArgument,
                        "feature '" + name + "' is not a command node"};
            }

            ArvGcFeatureNode* feature_node = ARV_GC_FEATURE_NODE(node);
            Status st = checkFeatureExecutable(feature_node, name);
            if (!st.ok()) return st;

            GError* error = nullptr;
            arv_gc_command_execute(ARV_GC_COMMAND(node), &error);
            if (error != nullptr) {
                return mapAravisError(&error, "executeCommand('" + name + "')",
                                      StatusCode::kInvalidArgument);
            }
            return Status::Ok();
        } catch (const std::exception& e) {
            return {StatusCode::kInternal, e.what()};
        } catch (...) {
            return {StatusCode::kInternal, "unknown exception in executeCommand()"};
        }
    }

    Status start() override {
        try {
            if (started_) {
                return {StatusCode::kFailedPrecondition, "camera acquisition is already started"};
            }
            if (control_lost_->load(std::memory_order_acquire)) {
                return {StatusCode::kUnavailable, "camera control lost"};
            }

            GError* error = nullptr;
            const char* format_cstr = arv_camera_get_pixel_format_as_string(camera_.get(), &error);
            if (error != nullptr) {
                return mapAravisError(&error, "read PixelFormat", StatusCode::kUnavailable);
            }
            const std::string format_name = safeStr(format_cstr);
            PixelFormat parsed_format = PixelFormat::kMono8;
            if (!parsePixelFormat(format_name, &parsed_format)) {
                return {StatusCode::kInvalidArgument,
                        "unsupported PixelFormat '" + format_name + "'"};
            }

            gint width = 0;
            gint height = 0;
            arv_camera_get_region(camera_.get(), nullptr, nullptr, &width, &height, &error);
            if (error != nullptr) {
                return mapAravisError(&error, "read image region", StatusCode::kUnavailable);
            }

            std::size_t row_bytes = 0;
            Status dim_st = validateDimensions(parsed_format, static_cast<int>(width),
                                               static_cast<int>(height), &row_bytes);
            if (!dim_st.ok()) return dim_st;

            const guint payload = arv_camera_get_payload(camera_.get(), &error);
            if (error != nullptr) {
                return mapAravisError(&error, "read PayloadSize", StatusCode::kUnavailable);
            }
            if (payload == 0) {
                return {StatusCode::kInvalidArgument, "camera reported zero payload size"};
            }

            setTlParamsLocked(true);
            struct TlUnlockGuard {
                AravisCamera* self = nullptr;
                ~TlUnlockGuard() {
                    if (self != nullptr) self->setTlParamsLocked(false);
                }
            } tl_guard{this};

            payload_ = payload;
            Status stream_st = startStream();
            if (!stream_st.ok()) return stream_st;

            tl_guard.self = nullptr;
            pixel_format_ = parsed_format;
            width_ = static_cast<int>(width);
            height_ = static_cast<int>(height);
            expected_row_bytes_ = row_bytes;
            frame_id_base_ = 0;
            last_frame_id_ = 0;
            last_alive_ = std::chrono::steady_clock::now();
            started_ = true;
            return Status::Ok();
        } catch (const std::exception& e) {
            return {StatusCode::kInternal, e.what()};
        } catch (...) {
            return {StatusCode::kInternal, "unknown exception in start()"};
        }
    }

    Status stop() override {
        try {
            if (!started_) return Status::Ok();

            stopStream();
            started_ = false;
            setTlParamsLocked(false);
            return Status::Ok();
        } catch (const std::exception& e) {
            return {StatusCode::kInternal, e.what()};
        } catch (...) {
            return {StatusCode::kInternal, "unknown exception in stop()"};
        }
    }

    Status grab(int timeout_ms, Frame* out) override {
        try {
            if (out == nullptr) {
                return {StatusCode::kInvalidArgument, "output frame pointer is null"};
            }
            if (timeout_ms < 0) {
                return {StatusCode::kInvalidArgument, "timeout_ms must be non-negative"};
            }
            if (!started_) {
                return {StatusCode::kFailedPrecondition, "camera acquisition has not been started"};
            }
            if (control_lost_->load(std::memory_order_acquire)) {
                return {StatusCode::kUnavailable, "camera control lost"};
            }

            if (stream_ == nullptr) {
                // 上次重新开始取图没有成功（见下面的 restartStream）
                return {StatusCode::kUnavailable, "camera stream is not running"};
            }

            using Clock = std::chrono::steady_clock;
            const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);

            for (;;) {
                if (control_lost_->load(std::memory_order_acquire)) {
                    return {StatusCode::kUnavailable, "camera control lost"};
                }

                ArvBuffer* buffer = nullptr;
                if (timeout_ms == 0) {
                    buffer = arv_stream_try_pop_buffer(stream_.get());
                } else {
                    const auto now = Clock::now();
                    if (now >= deadline) {
                        return {StatusCode::kDeadlineExceeded,
                                "timed out waiting for camera frame"};
                    }
                    const auto remaining_us =
                        std::chrono::duration_cast<std::chrono::microseconds>(deadline - now)
                            .count();
                    const guint64 wait_us =
                        remaining_us > 0 ? static_cast<guint64>(remaining_us) : 1;
                    buffer = arv_stream_timeout_pop_buffer(stream_.get(), wait_us);
                }

                if (buffer == nullptr) {
                    if (control_lost_->load(std::memory_order_acquire)) {
                        return {StatusCode::kUnavailable, "camera control lost"};
                    }
                    const Status alive_st = checkUsbAlive();
                    if (!alive_st.ok()) return alive_st;
                    if (timeout_ms == 0 || Clock::now() >= deadline) {
                        return {StatusCode::kDeadlineExceeded,
                                "timed out waiting for camera frame"};
                    }
                    continue;
                }
                last_alive_ = Clock::now();

                // 无论该帧成功、残缺或出错，都立即把 ArvBuffer 还回流，不让调用方占住驱动缓冲区。
                BufferReturnGuard guard{stream_.get(), buffer};

                const ArvBufferStatus buffer_status = arv_buffer_get_status(buffer);
                if (buffer_status != ARV_BUFFER_STATUS_SUCCESS) {
                    // USB 上一帧少了一截以后，后面每一帧的数据都会错位，Aravis 不会自己对齐，
                    // 要重新开始取图。只是长度不对（SIZE_MISMATCH）说明帧尾还在原位，不用重来。
                    if (isUsb() && buffer_status == ARV_BUFFER_STATUS_MISSING_PACKETS) {
                        guard.releaseNow();
                        const Status restart_st = restartStream();
                        if (!restart_st.ok()) return restart_st;
                    }
                    continue;
                }
                const ArvBufferPayloadType payload_type = arv_buffer_get_payload_type(buffer);
                if (payload_type != ARV_BUFFER_PAYLOAD_TYPE_IMAGE &&
                    payload_type != ARV_BUFFER_PAYLOAD_TYPE_EXTENDED_CHUNK_DATA &&
                    payload_type != ARV_BUFFER_PAYLOAD_TYPE_MULTIPART) {
                    continue;
                }

                std::size_t data_size = 0;
                const void* raw_data = arv_buffer_get_image_data(buffer, &data_size);
                const int buf_w = static_cast<int>(arv_buffer_get_image_width(buffer));
                const int buf_h = static_cast<int>(arv_buffer_get_image_height(buffer));
                gint x_padding = 0;
                gint y_padding = 0;
                arv_buffer_get_image_padding(buffer, &x_padding, &y_padding);

                if (raw_data == nullptr || buf_w != width_ || buf_h != height_ || x_padding < 0) {
                    continue;
                }
                const std::size_t src_stride =
                    expected_row_bytes_ + static_cast<std::size_t>(x_padding);
                const std::size_t min_bytes =
                    height_ > 1
                        ? static_cast<std::size_t>(height_ - 1) * src_stride + expected_row_bytes_
                        : expected_row_bytes_;
                if (data_size < min_bytes) {
                    continue;
                }

                const OutputFormat out_fmt = outputFormatOf(pixel_format_);
                Image dst = acquirePooledImage(width_, height_, out_fmt.channels, out_fmt.depth);
                Status conv =
                    convertPixelBuffer(pixel_format_, static_cast<const std::uint8_t*>(raw_data),
                                       data_size, width_, height_, src_stride, &dst);

                std::uint64_t frame_id =
                    static_cast<std::uint64_t>(arv_buffer_get_frame_id(buffer));
                if (isUsb()) {
                    // USB3 Vision 每次开始取图都从 0 数，加 1 让 0 只表示不提供；中途重新开始过的
                    // 接着上次的往后数。
                    frame_id += frame_id_base_ + 1;
                    last_frame_id_ = frame_id;
                }
                const std::uint64_t device_ts =
                    static_cast<std::uint64_t>(arv_buffer_get_timestamp(buffer));
                const std::uint64_t system_ts_ns =
                    static_cast<std::uint64_t>(arv_buffer_get_system_timestamp(buffer));

                // 转换完成后立刻归还缓冲区，再去填充返回结构。
                guard.releaseNow();

                if (!conv.ok()) return conv;

                dst.camera_id = device_info_.id;
                dst.calibration_id.clear();
                dst.timestamp_ns = hostTimestampFromSystemNs(system_ts_ns);

                out->image = std::move(dst);
                out->frame_id = frame_id;
                out->device_timestamp = device_ts;
                return Status::Ok();
            }
        } catch (const std::exception& e) {
            return {StatusCode::kInternal, e.what()};
        } catch (...) {
            return {StatusCode::kInternal, "unknown exception in grab()"};
        }
    }

private:
    bool isUsb() const { return usb_open_ != nullptr; }

    // 建一条流、放好缓冲区、让相机开始出图。
    Status startStream() {
        GError* error = nullptr;
        ArvStreamPtr stream(arv_camera_create_stream(camera_.get(), nullptr, nullptr, &error));
        if (error != nullptr || !stream) {
            return mapAravisError(&error, "create Aravis stream", StatusCode::kUnavailable);
        }

        for (int i = 0; i < buffer_count_; ++i) {
            arv_stream_push_buffer(stream.get(), arv_buffer_new(payload_, nullptr));
        }

        arv_camera_start_acquisition(camera_.get(), &error);
        if (error != nullptr) {
            return mapAravisError(&error, "start acquisition", StatusCode::kUnavailable);
        }
        stream_ = std::move(stream);
        return Status::Ok();
    }

    void stopStream() {
        GError* error = nullptr;
        arv_camera_stop_acquisition(camera_.get(), &error);
        g_clear_error(&error);

        stream_.reset();  // 同时停止收流线程并释放流中全部缓冲区
    }

    // 停下再开始，帧号接着往后数。这一次坏掉的帧算丢了一帧。
    Status restartStream() {
        frame_id_base_ = last_frame_id_ + 1;
        last_frame_id_ = frame_id_base_;
        stopStream();
        if (control_lost_->load(std::memory_order_acquire)) {
            return {StatusCode::kUnavailable, "camera control lost"};
        }
        return startStream();
    }

    // 拔掉 USB 相机时系统不一定通知到，等不到图时就读一次相机的寄存器看它还在不在。
    Status checkUsbAlive() {
        if (!isUsb()) return Status::Ok();
        const auto now = std::chrono::steady_clock::now();
        if (now - last_alive_ < kUsbAliveCheckInterval) return Status::Ok();
        last_alive_ = now;

        std::uint32_t version = 0;  // 地址 0 是协议版本，每台 USB3 Vision 相机都有，读它没有副作用
        GError* error = nullptr;
        if (arv_device_read_memory(arv_camera_get_device(camera_.get()), 0, sizeof(version),
                                   &version, &error) &&
            error == nullptr) {
            return Status::Ok();
        }
        return {StatusCode::kUnavailable,
                "camera does not respond: " + takeGErrorMessage(&error, "no answer")};
    }

    Status checkFeatureWritable(ArvGcFeatureNode* feature_node, const std::string& name) const {
        GError* error = nullptr;
        const gboolean implemented = arv_gc_feature_node_is_implemented(feature_node, &error);
        if (error != nullptr) {
            return mapAravisError(&error, "check feature '" + name + "'", StatusCode::kUnavailable);
        }
        if (!implemented) {
            return {StatusCode::kNotFound, "feature '" + name + "' is not implemented"};
        }
        if (started_ && isLockedDuringAcquisition(name)) {
            return {StatusCode::kFailedPrecondition,
                    "feature '" + name + "' cannot be modified while acquisition is active"};
        }
        const gboolean available = arv_gc_feature_node_is_available(feature_node, &error);
        if (error != nullptr) {
            return mapAravisError(&error, "check feature '" + name + "' availability",
                                  StatusCode::kUnavailable);
        }
        if (!available) {
            return {StatusCode::kFailedPrecondition,
                    "feature '" + name + "' is currently not available"};
        }
        const gboolean locked = arv_gc_feature_node_is_locked(feature_node, &error);
        if (error != nullptr) {
            return mapAravisError(&error, "check feature '" + name + "' lock state",
                                  StatusCode::kUnavailable);
        }
        if (locked) {
            return {StatusCode::kFailedPrecondition, "feature '" + name + "' is currently locked"};
        }
        const ArvGcAccessMode access = arv_gc_feature_node_get_actual_access_mode(feature_node);
        if (access == ARV_GC_ACCESS_MODE_RO) {
            return {StatusCode::kFailedPrecondition, "feature '" + name + "' is read-only"};
        }
        return Status::Ok();
    }

    Status checkFeatureReadable(ArvGcFeatureNode* feature_node, const std::string& name) const {
        GError* error = nullptr;
        const gboolean implemented = arv_gc_feature_node_is_implemented(feature_node, &error);
        if (error != nullptr) {
            return mapAravisError(&error, "check feature '" + name + "'", StatusCode::kUnavailable);
        }
        if (!implemented) {
            return {StatusCode::kNotFound, "feature '" + name + "' is not implemented"};
        }
        const gboolean available = arv_gc_feature_node_is_available(feature_node, &error);
        if (error != nullptr) {
            return mapAravisError(&error, "check feature '" + name + "' availability",
                                  StatusCode::kUnavailable);
        }
        if (!available) {
            return {StatusCode::kFailedPrecondition,
                    "feature '" + name + "' is currently not available"};
        }
        const ArvGcAccessMode access = arv_gc_feature_node_get_actual_access_mode(feature_node);
        if (access == ARV_GC_ACCESS_MODE_WO) {
            return {StatusCode::kFailedPrecondition, "feature '" + name + "' is write-only"};
        }
        return Status::Ok();
    }

    Status checkFeatureExecutable(ArvGcFeatureNode* feature_node, const std::string& name) const {
        GError* error = nullptr;
        const gboolean implemented = arv_gc_feature_node_is_implemented(feature_node, &error);
        if (error != nullptr) {
            return mapAravisError(&error, "check command '" + name + "'", StatusCode::kUnavailable);
        }
        if (!implemented) {
            return {StatusCode::kNotFound, "command '" + name + "' is not implemented"};
        }
        const gboolean available = arv_gc_feature_node_is_available(feature_node, &error);
        if (error != nullptr) {
            return mapAravisError(&error, "check command '" + name + "' availability",
                                  StatusCode::kUnavailable);
        }
        if (!available) {
            return {StatusCode::kFailedPrecondition,
                    "command '" + name + "' is currently not available"};
        }
        const gboolean locked = arv_gc_feature_node_is_locked(feature_node, &error);
        if (error != nullptr) {
            return mapAravisError(&error, "check command '" + name + "' lock state",
                                  StatusCode::kUnavailable);
        }
        if (locked) {
            return {StatusCode::kFailedPrecondition, "command '" + name + "' is currently locked"};
        }
        return Status::Ok();
    }

    void setTlParamsLocked(bool locked) {
        ArvDevice* dev = arv_camera_get_device(camera_.get());
        if (dev == nullptr) return;
        ArvGcNode* node = arv_device_get_feature(dev, "TLParamsLocked");
        if (node == nullptr || !ARV_IS_GC_INTEGER(node)) return;
        GError* error = nullptr;
        arv_gc_integer_set_value(ARV_GC_INTEGER(node), locked ? 1 : 0, &error);
        g_clear_error(&error);
    }

    // 复用引用计数为 1 且尺寸、格式一致的池内图像；稳定运行时 grab() 不再新分配像素内存。
    Image acquirePooledImage(int width, int height, int channels, PixelDepth depth) {
        for (Image& slot : image_pool_) {
            if (slot.data && slot.data.use_count() == 1 && slot.width == width &&
                slot.height == height && slot.channels == channels && slot.depth == depth) {
                return slot;
            }
        }
        Image fresh = Image::allocate(width, height, channels, depth);
        for (Image& slot : image_pool_) {
            if (slot.data && slot.data.use_count() == 1) {
                slot = fresh;
                return fresh;
            }
        }
        const std::size_t max_pool_slots =
            static_cast<std::size_t>(buffer_count_ > 2 ? buffer_count_ : 4);
        if (image_pool_.size() < max_pool_slots) {
            image_pool_.push_back(fresh);
        }
        return fresh;
    }

    std::shared_ptr<const UsbCamera> usb_open_;  // 写在 camera_ 前面，相机关掉以后才放掉
    ArvCameraPtr camera_;
    ArvStreamPtr stream_;
    CameraDeviceInfo device_info_;
    int buffer_count_ = kDefaultBufferCount;
    bool started_ = false;
    PixelFormat pixel_format_ = PixelFormat::kMono8;
    int width_ = 0;
    int height_ = 0;
    std::size_t expected_row_bytes_ = 0;
    guint payload_ = 0;
    // 下面三个只有 USB 相机用
    std::uint64_t frame_id_base_ = 0;
    std::uint64_t last_frame_id_ = 0;
    std::chrono::steady_clock::time_point last_alive_{};
    std::vector<Image> image_pool_;
    std::shared_ptr<std::atomic<bool>> control_lost_;
    gulong control_lost_handler_id_ = 0;
};

class AravisCameraDriver final : public ICameraDriver {
public:
    CameraDriverInfo info() const override {
        CameraDriverInfo info;
        info.name = kDriverName;
        info.version = kDriverVersion;
        info.license = kDriverLicense;
        info.summary = kDriverSummary;
        return info;
    }

    bool available() const override { return true; }

    Status enumerate(std::vector<CameraDeviceInfo>* out) override {
        try {
            if (out == nullptr) {
                return {StatusCode::kInvalidArgument, "output device list pointer is null"};
            }
            out->clear();

            std::lock_guard<std::mutex> lock(aravisGlobalMutex());
            updateDeviceListLocked();
            const unsigned int count = arv_get_n_devices();
            out->reserve(count);

            for (unsigned int i = 0; i < count; ++i) {
                const char* protocol = arv_get_device_protocol(i);
                // 模拟相机只用于测试和演示，enumerate() 不列出。
                if (protocol != nullptr && std::strcmp(protocol, "Fake") == 0) continue;

                CameraDeviceInfo dev;
                dev.id = safeStr(arv_get_device_id(i));
                dev.vendor = safeStr(arv_get_device_vendor(i));
                dev.model = safeStr(arv_get_device_model(i));
                dev.serial = safeStr(arv_get_device_serial_nbr(i));
                dev.transport = mapProtocolToTransport(protocol);
                dev.address = safeStr(arv_get_device_address(i));
                out->push_back(std::move(dev));
            }

            // 查 USB 失败（例如系统里没有 USB 控制器）不影响用 GigE 相机，不算出错。
            std::vector<UsbCamera> usb_cameras;
            listUsbCameras(&usb_cameras);
            for (UsbCamera& usb : usb_cameras) out->push_back(std::move(usb.info));
            return Status::Ok();
        } catch (const std::exception& e) {
            return {StatusCode::kInternal, e.what()};
        } catch (...) {
            return {StatusCode::kInternal, "unknown exception in enumerate()"};
        }
    }

    Status open(const CameraOpenSpec& spec, std::unique_ptr<ICamera>* out) override {
        try {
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
            for (const auto& kv : spec.options) {
                if (kv.first.rfind(kOptionPrefix, 0) == 0) {
                    return {StatusCode::kInvalidArgument,
                            "unknown acquire.aravis option '" + kv.first + "'"};
                }
            }

            const int buffer_count =
                spec.buffer_count == 0 ? kDefaultBufferCount : spec.buffer_count;
            const bool is_fake = spec.id.rfind(kFakePrefix, 0) == 0;

            ArvCameraPtr camera;
            CameraDeviceInfo device_info;
            std::shared_ptr<const UsbCamera> usb_open;

            {
                std::lock_guard<std::mutex> lock(aravisGlobalMutex());
                if (is_fake) {
                    arv_enable_interface("Fake");
                }
                UsbCamera usb;
                if (!is_fake && findUsbCameraLocked(spec.id, &usb)) {
                    const Status usb_st = openUsbLocked(usb, &camera);
                    if (!usb_st.ok()) return usb_st;
                    usb_open = markUsbCameraOpen(usb);
                    device_info = usb.info;
                } else {
                    disableAravisUsbLocked();
                    GError* error = nullptr;
                    camera.reset(arv_camera_new(spec.id.c_str(), &error));
                    if (!camera || error != nullptr) {
                        return mapOpenError(&error, spec.id);
                    }
                    device_info = queryDeviceInfoLocked(camera.get(), spec.id, is_fake);
                }
            }

            ArvDevice* dev = arv_camera_get_device(camera.get());
            if (dev == nullptr) {
                return {StatusCode::kInternal, "Aravis camera has no underlying device"};
            }

            // GigE Vision 相机在控制权被其他客户端占着时，arv_camera_new
            // 可能静默退化成只读监控连接， 这里显式检查控制权，确保同一台 GigE
            // 相机同时只能由一个控制端打开。
            if (arv_camera_is_gv_device(camera.get()) &&
                !arv_gv_device_is_controller(ARV_GV_DEVICE(dev))) {
                return {StatusCode::kUnavailable,
                        "camera '" + spec.id +
                            "' is already controlled by another client (failed to acquire GigE "
                            "Vision control access)"};
            }

            // 开启 GenICam 范围检查和访问权限检查，确保越界值与只读寄存器被及时拦截。
            arv_device_set_range_check_policy(dev, ARV_RANGE_CHECK_POLICY_ENABLE);
            arv_device_set_access_check_policy(dev, ARV_ACCESS_CHECK_POLICY_ENABLE);

            if (arv_camera_is_gv_device(camera.get())) {
                GError* pkt_error = nullptr;
                arv_camera_gv_auto_packet_size(camera.get(), &pkt_error);
                g_clear_error(&pkt_error);  // 包大小协商失败不算错误
            }

            auto control_lost = std::make_shared<std::atomic<bool>>(false);
            auto* cb_data = new std::shared_ptr<std::atomic<bool>>(control_lost);
            const gulong handler_id =
                g_signal_connect_data(dev, "control-lost", G_CALLBACK(&onControlLost), cb_data,
                                      &destroyControlLostData, static_cast<GConnectFlags>(0));
            if (handler_id == 0) delete cb_data;

            *out = std::make_unique<AravisCamera>(std::move(camera), std::move(device_info),
                                                  std::move(usb_open), buffer_count,
                                                  std::move(control_lost), handler_id);
            return Status::Ok();
        } catch (const std::exception& e) {
            return {StatusCode::kInternal, e.what()};
        } catch (...) {
            return {StatusCode::kInternal, "unknown exception in open()"};
        }
    }

private:
    // USB 相机由 usb_cameras.cpp 找，Aravis 只管 GigE 和模拟相机：Aravis 的 ID 用的是
    // GUID，和机身上写的型号对不上，打不开的相机它也不列。
    static void disableAravisUsbLocked() {
#if ARAVIS_HAS_USB
        arv_disable_interface("USB3Vision");
#endif
    }

    static void updateDeviceListLocked() {
        disableAravisUsbLocked();
        arv_update_device_list();
    }

    static bool findUsbCameraLocked(const std::string& id, UsbCamera* out) {
        std::vector<UsbCamera> cameras;
        listUsbCameras(&cameras);
        for (UsbCamera& camera : cameras) {
            if (camera.info.id != id) continue;
            *out = std::move(camera);
            return true;
        }
        return false;
    }

    static Status openUsbLocked(const UsbCamera& usb, ArvCameraPtr* out) {
#if ARAVIS_HAS_USB
        if (usb.open_here) {
            return {StatusCode::kUnavailable, "camera '" + usb.info.id + "' is already open"};
        }
        if (!usb.info.problem.ok()) {
            return {usb.info.problem.code(),
                    "camera '" + usb.info.id + "': " + usb.info.problem.message()};
        }
        GError* error = nullptr;
        const std::unique_ptr<ArvDevice, GObjectDeleter> device(
            arv_uv_device_new(usb.vendor.c_str(), usb.product.c_str(), usb.serial.c_str(), &error));
        if (!device || error != nullptr) return mapUsbOpenError(&error, usb.info.id);
        out->reset(arv_camera_new_with_device(device.get(), &error));
        if (!*out || error != nullptr) return mapUsbOpenError(&error, usb.info.id);
        return Status::Ok();
#else
        (void)out;
        return {StatusCode::kUnavailable, "camera '" + usb.info.id + "': no USB3 Vision support"};
#endif
    }

    static CameraDeviceInfo queryDeviceInfoLocked(ArvCamera* camera,
                                                  const std::string& requested_id, bool is_fake) {
        CameraDeviceInfo info;
        GError* err = nullptr;
        info.vendor = safeStr(arv_camera_get_vendor_name(camera, &err));
        g_clear_error(&err);
        info.model = safeStr(arv_camera_get_model_name(camera, &err));
        g_clear_error(&err);
        info.serial = safeStr(arv_camera_get_device_serial_number(camera, &err));
        g_clear_error(&err);

        ArvDevice* dev = arv_camera_get_device(camera);
        if (arv_camera_is_gv_device(camera) && dev != nullptr) {
            info.transport = "gige";
            GSocketAddress* sock_addr = arv_gv_device_get_device_address(ARV_GV_DEVICE(dev));
            if (sock_addr != nullptr && G_IS_INET_SOCKET_ADDRESS(sock_addr)) {
                GInetAddress* inet_addr =
                    g_inet_socket_address_get_address(G_INET_SOCKET_ADDRESS(sock_addr));
                if (inet_addr != nullptr) {
                    GCharPtr ip(g_inet_address_to_string(inet_addr));
                    info.address = safeStr(ip.get());
                }
            }
        } else if (is_fake) {
            info.transport = "sim";
            info.address.clear();
        }

        // 优先从 Aravis 设备列表匹配规范设备 ID（与 enumerate() 一致）。
        // 先查缓存列表避免每次 open() 都等 1 秒发现；缓存里匹配不到（例如没先调 enumerate() 就按
        // IP 打开，或同一 IP 换了相机）时，在当前全局锁内刷新一次设备列表再匹配。
        auto matchFromDeviceList = [&](bool strict_cached_match) -> bool {
            const unsigned int count = arv_get_n_devices();
            for (unsigned int i = 0; i < count; ++i) {
                const std::string dev_id = safeStr(arv_get_device_id(i));
                const std::string dev_addr = safeStr(arv_get_device_address(i));
                bool matched = (dev_id == requested_id);
                if (!matched && !info.address.empty() && dev_addr == info.address) {
                    if (!strict_cached_match) {
                        matched = true;
                    } else {
                        const std::string dev_vendor = safeStr(arv_get_device_vendor(i));
                        const std::string dev_model = safeStr(arv_get_device_model(i));
                        const std::string dev_serial = safeStr(arv_get_device_serial_nbr(i));
                        matched =
                            (info.vendor.empty() || dev_vendor.empty() ||
                             dev_vendor == info.vendor) &&
                            (info.model.empty() || dev_model.empty() || dev_model == info.model) &&
                            (info.serial.empty() || dev_serial == info.serial);
                    }
                }
                if (matched) {
                    info.id = dev_id;
                    if (info.vendor.empty()) info.vendor = safeStr(arv_get_device_vendor(i));
                    if (info.model.empty()) info.model = safeStr(arv_get_device_model(i));
                    if (info.serial.empty()) info.serial = safeStr(arv_get_device_serial_nbr(i));
                    if (info.transport.empty()) {
                        info.transport = mapProtocolToTransport(arv_get_device_protocol(i));
                    }
                    return true;
                }
            }
            return false;
        };

        if (!matchFromDeviceList(/*strict_cached_match=*/true) && !is_fake) {
            updateDeviceListLocked();
            matchFromDeviceList(/*strict_cached_match=*/false);
        }

        if (info.id.empty()) {
            if (!is_fake && !info.vendor.empty() && !info.model.empty() && !info.serial.empty()) {
                info.id = info.vendor + "-" + info.model + "-" + info.serial;
            } else {
                info.id = requested_id;
            }
        }
        return info;
    }
};

std::unique_ptr<ICameraDriver> createDriver() { return std::make_unique<AravisCameraDriver>(); }

}  // namespace
}  // namespace acquire_aravis
}  // namespace oi

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* r, oi::Status* s) {
    if (r == nullptr || s == nullptr) return;
    *s = r->addCameraDriver(&oi::acquire_aravis::createDriver);
}
