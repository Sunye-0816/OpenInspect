// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "oi/genicam_features.h"

#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <utility>

namespace oi {
namespace genicam {
namespace {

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

Status checkFeatureWritable(ArvGcFeatureNode* feature_node, const std::string& name,
                            bool acquiring) {
    GError* error = nullptr;
    const gboolean implemented = arv_gc_feature_node_is_implemented(feature_node, &error);
    if (error != nullptr) {
        return mapAravisError(&error, "check feature '" + name + "'", StatusCode::kUnavailable);
    }
    if (!implemented) {
        return {StatusCode::kNotFound, "feature '" + name + "' is not implemented"};
    }
    if (acquiring && isLockedDuringAcquisition(name)) {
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

Status checkFeatureReadable(ArvGcFeatureNode* feature_node, const std::string& name) {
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

Status checkFeatureExecutable(ArvGcFeatureNode* feature_node, const std::string& name) {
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

}  // namespace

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

Status setFeature(ArvDevice* device, const std::string& name, const std::string& value,
                  bool acquiring) {
    try {
        if (name.empty()) return {StatusCode::kNotFound, "feature name is empty"};
        ArvGcNode* node = arv_device_get_feature(device, name.c_str());
        if (node == nullptr || !ARV_IS_GC_FEATURE_NODE(node)) {
            return {StatusCode::kNotFound, "feature '" + name + "' not found"};
        }

        // 命令节点只能通过 executeCommand 调用，不接受 setFeature。
        if (ARV_IS_GC_COMMAND(node)) {
            return {StatusCode::kInvalidArgument,
                    "feature '" + name + "' is a command node; use executeCommand()"};
        }

        ArvGcFeatureNode* feature_node = ARV_GC_FEATURE_NODE(node);
        Status st = checkFeatureWritable(feature_node, name, acquiring);
        if (!st.ok()) return st;

        GError* error = nullptr;
        // 注意：ArvGcEnumeration 同时实现 ArvGcInteger，必须先判断枚举再判断整数。
        if (ARV_IS_GC_ENUMERATION(node)) {
            arv_gc_enumeration_set_string_value(ARV_GC_ENUMERATION(node), value.c_str(), &error);
            if (error != nullptr) {
                return mapAravisError(&error, "setFeature('" + name + "')",
                                      StatusCode::kInvalidArgument);
            }
            return Status::Ok();
        }
        if (ARV_IS_GC_INTEGER(node)) {
            std::int64_t parsed = 0;
            if (!parseDecimalInt64(value, &parsed)) {
                return {StatusCode::kInvalidArgument,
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
                return {
                    StatusCode::kInvalidArgument,
                    "feature '" + name + "' expects \"true\" or \"false\", got '" + value + "'"};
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

Status getFeature(ArvDevice* device, const std::string& name, std::string* value) {
    try {
        if (value == nullptr) {
            return {StatusCode::kInvalidArgument, "output value pointer is null"};
        }
        value->clear();
        if (name.empty()) return {StatusCode::kNotFound, "feature name is empty"};

        ArvGcNode* node = arv_device_get_feature(device, name.c_str());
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
            const char* str = arv_gc_enumeration_get_string_value(ARV_GC_ENUMERATION(node), &error);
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

Status getFeatureRange(ArvDevice* device, const std::string& name, CameraFeatureRange* out) {
    try {
        if (out == nullptr) return {StatusCode::kInvalidArgument, "out is null"};
        if (name.empty()) return {StatusCode::kNotFound, "feature name is empty"};
        ArvGcNode* node = arv_device_get_feature(device, name.c_str());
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

Status executeCommand(ArvDevice* device, const std::string& name) {
    try {
        if (name.empty()) return {StatusCode::kNotFound, "command name is empty"};
        ArvGcNode* node = arv_device_get_feature(device, name.c_str());
        if (node == nullptr || !ARV_IS_GC_FEATURE_NODE(node)) {
            return {StatusCode::kNotFound, "command '" + name + "' not found"};
        }
        if (!ARV_IS_GC_COMMAND(node)) {
            return {StatusCode::kInvalidArgument, "feature '" + name + "' is not a command node"};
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

void setTlParamsLocked(ArvDevice* device, bool locked) {
    if (device == nullptr) return;
    ArvGcNode* node = arv_device_get_feature(device, "TLParamsLocked");
    if (node == nullptr || !ARV_IS_GC_INTEGER(node)) return;
    GError* error = nullptr;
    arv_gc_integer_set_value(ARV_GC_INTEGER(node), locked ? 1 : 0, &error);
    g_clear_error(&error);
}

}  // namespace genicam
}  // namespace oi
