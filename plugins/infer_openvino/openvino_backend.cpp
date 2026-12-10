// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// OpenVINO 推理后端插件 infer.openvino（仅使用 C 接口，运行时按完整路径加载插件旁边 openvino/
// 目录里的 C 运行库，不在链接时依赖 OpenVINO）。进程内只加载一次、只建一个 ov_core_t，
// 退出时不释放也不调用 ov_shutdown。
#include "openvino_backend.h"

#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <limits>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "oi/platform.h"

namespace fs = std::filesystem;

namespace oi {
namespace infer_openvino {
namespace {

static_assert(sizeof(bool) == 1, "OpenVINO BOOLEAN tensor expects 1-byte bool");

constexpr char kBackendName[] = "infer.openvino";
constexpr char kBackendVersion[] = "0.1.0";
constexpr int kBackendPriority = 200;
constexpr char kBackendLicense[] = "Apache-2.0 AND MIT AND BSD-3-Clause AND BSL-1.0 AND Zlib";
constexpr char kOptionPrefix[] = "openvino.";
constexpr std::size_t kOptionPrefixLen = sizeof(kOptionPrefix) - 1;

// 用到的 OpenVINO C 接口函数表，指针类型均取自 <openvino/c/openvino.h>。
struct OvApi {
    decltype(&ov_free) free = nullptr;
    decltype(&ov_get_last_err_msg) get_last_err_msg = nullptr;
    decltype(&ov_get_error_info) get_error_info = nullptr;
    decltype(&ov_get_openvino_version) get_openvino_version = nullptr;
    decltype(&ov_version_free) version_free = nullptr;
    decltype(&ov_core_create) core_create = nullptr;
    decltype(&ov_core_free) core_free = nullptr;
    decltype(&ov_core_get_available_devices) core_get_available_devices = nullptr;
    decltype(&ov_available_devices_free) available_devices_free = nullptr;
    decltype(&ov_core_get_property) core_get_property = nullptr;
#if defined(_WIN32)
    // Windows 上 char* 路径不是 UTF-8，中文路径必须用宽字符版本。
    decltype(&ov_core_read_model_unicode) core_read_model = nullptr;
#else
    decltype(&ov_core_read_model) core_read_model = nullptr;
#endif
    decltype(&ov_model_free) model_free = nullptr;
    decltype(&ov_model_inputs_size) model_inputs_size = nullptr;
    decltype(&ov_model_outputs_size) model_outputs_size = nullptr;
    decltype(&ov_model_const_input_by_index) model_const_input_by_index = nullptr;
    decltype(&ov_model_const_output_by_index) model_const_output_by_index = nullptr;
    decltype(&ov_output_const_port_free) output_const_port_free = nullptr;
    decltype(&ov_port_get_any_name) port_get_any_name = nullptr;
    decltype(&ov_port_get_partial_shape) port_get_partial_shape = nullptr;
    decltype(&ov_port_get_element_type) port_get_element_type = nullptr;
    decltype(&ov_partial_shape_free) partial_shape_free = nullptr;
    decltype(&ov_rank_is_dynamic) rank_is_dynamic = nullptr;
    decltype(&ov_dimension_is_dynamic) dimension_is_dynamic = nullptr;
    decltype(&ov_core_compile_model_props) core_compile_model_props = nullptr;
    decltype(&ov_compiled_model_get_property) compiled_model_get_property = nullptr;
    decltype(&ov_compiled_model_free) compiled_model_free = nullptr;
    decltype(&ov_compiled_model_create_infer_request) create_infer_request = nullptr;
    decltype(&ov_infer_request_free) infer_request_free = nullptr;
    decltype(&ov_infer_request_set_input_tensor_by_index) set_input_tensor_by_index = nullptr;
    decltype(&ov_infer_request_infer) infer = nullptr;
    decltype(&ov_infer_request_get_output_tensor_by_index) get_output_tensor_by_index = nullptr;
    decltype(&ov_shape_create) shape_create = nullptr;
    decltype(&ov_shape_free) shape_free = nullptr;
    decltype(&ov_tensor_create_from_host_ptr) tensor_create_from_host_ptr = nullptr;
    decltype(&ov_tensor_free) tensor_free = nullptr;
    decltype(&ov_tensor_get_shape) tensor_get_shape = nullptr;
    decltype(&ov_tensor_get_element_type) tensor_get_element_type = nullptr;
    decltype(&ov_tensor_get_size) tensor_get_size = nullptr;
    decltype(&ov_tensor_data) tensor_data = nullptr;
};

template <typename Fn>
class ScopeGuard {
public:
    explicit ScopeGuard(Fn fn) : fn_(std::move(fn)) {}
    ~ScopeGuard() {
        if (active_) fn_();
    }
    ScopeGuard(const ScopeGuard&) = delete;
    ScopeGuard& operator=(const ScopeGuard&) = delete;
    void dismiss() { active_ = false; }

private:
    Fn fn_;
    bool active_ = true;
};

template <typename Fn>
ScopeGuard<Fn> makeGuard(Fn fn) {
    return ScopeGuard<Fn>(std::move(fn));
}

template <typename Fn>
bool resolveSymbol(void* handle, const char* name, Fn* fn, std::string* missing_name) {
    *fn = reinterpret_cast<Fn>(oi::findSymbol(handle, name));
    if (*fn == nullptr && missing_name != nullptr && missing_name->empty()) {
        *missing_name = name;
    }
    return *fn != nullptr;
}

bool resolveAllSymbols(void* h, OvApi* a, std::string* missing_name) {
    bool ok = true;
    ok &= resolveSymbol(h, "ov_free", &a->free, missing_name);
    ok &= resolveSymbol(h, "ov_get_last_err_msg", &a->get_last_err_msg, missing_name);
    ok &= resolveSymbol(h, "ov_get_error_info", &a->get_error_info, missing_name);
    ok &= resolveSymbol(h, "ov_get_openvino_version", &a->get_openvino_version, missing_name);
    ok &= resolveSymbol(h, "ov_version_free", &a->version_free, missing_name);
    ok &= resolveSymbol(h, "ov_core_create", &a->core_create, missing_name);
    ok &= resolveSymbol(h, "ov_core_free", &a->core_free, missing_name);
    ok &= resolveSymbol(h, "ov_core_get_available_devices", &a->core_get_available_devices,
                        missing_name);
    ok &= resolveSymbol(h, "ov_available_devices_free", &a->available_devices_free, missing_name);
    ok &= resolveSymbol(h, "ov_core_get_property", &a->core_get_property, missing_name);
#if defined(_WIN32)
    ok &= resolveSymbol(h, "ov_core_read_model_unicode", &a->core_read_model, missing_name);
#else
    ok &= resolveSymbol(h, "ov_core_read_model", &a->core_read_model, missing_name);
#endif
    ok &= resolveSymbol(h, "ov_model_free", &a->model_free, missing_name);
    ok &= resolveSymbol(h, "ov_model_inputs_size", &a->model_inputs_size, missing_name);
    ok &= resolveSymbol(h, "ov_model_outputs_size", &a->model_outputs_size, missing_name);
    ok &= resolveSymbol(h, "ov_model_const_input_by_index", &a->model_const_input_by_index,
                        missing_name);
    ok &= resolveSymbol(h, "ov_model_const_output_by_index", &a->model_const_output_by_index,
                        missing_name);
    ok &= resolveSymbol(h, "ov_output_const_port_free", &a->output_const_port_free, missing_name);
    ok &= resolveSymbol(h, "ov_port_get_any_name", &a->port_get_any_name, missing_name);
    ok &= resolveSymbol(h, "ov_port_get_partial_shape", &a->port_get_partial_shape, missing_name);
    ok &= resolveSymbol(h, "ov_port_get_element_type", &a->port_get_element_type, missing_name);
    ok &= resolveSymbol(h, "ov_partial_shape_free", &a->partial_shape_free, missing_name);
    ok &= resolveSymbol(h, "ov_rank_is_dynamic", &a->rank_is_dynamic, missing_name);
    ok &= resolveSymbol(h, "ov_dimension_is_dynamic", &a->dimension_is_dynamic, missing_name);
    ok &=
        resolveSymbol(h, "ov_core_compile_model_props", &a->core_compile_model_props, missing_name);
    ok &= resolveSymbol(h, "ov_compiled_model_get_property", &a->compiled_model_get_property,
                        missing_name);
    ok &= resolveSymbol(h, "ov_compiled_model_free", &a->compiled_model_free, missing_name);
    ok &= resolveSymbol(h, "ov_compiled_model_create_infer_request", &a->create_infer_request,
                        missing_name);
    ok &= resolveSymbol(h, "ov_infer_request_free", &a->infer_request_free, missing_name);
    ok &= resolveSymbol(h, "ov_infer_request_set_input_tensor_by_index",
                        &a->set_input_tensor_by_index, missing_name);
    ok &= resolveSymbol(h, "ov_infer_request_infer", &a->infer, missing_name);
    ok &= resolveSymbol(h, "ov_infer_request_get_output_tensor_by_index",
                        &a->get_output_tensor_by_index, missing_name);
    ok &= resolveSymbol(h, "ov_shape_create", &a->shape_create, missing_name);
    ok &= resolveSymbol(h, "ov_shape_free", &a->shape_free, missing_name);
    ok &= resolveSymbol(h, "ov_tensor_create_from_host_ptr", &a->tensor_create_from_host_ptr,
                        missing_name);
    ok &= resolveSymbol(h, "ov_tensor_free", &a->tensor_free, missing_name);
    ok &= resolveSymbol(h, "ov_tensor_get_shape", &a->tensor_get_shape, missing_name);
    ok &= resolveSymbol(h, "ov_tensor_get_element_type", &a->tensor_get_element_type, missing_name);
    ok &= resolveSymbol(h, "ov_tensor_get_size", &a->tensor_get_size, missing_name);
    ok &= resolveSymbol(h, "ov_tensor_data", &a->tensor_data, missing_name);
    return ok;
}

std::string formatOvError(const OvApi& api, const std::string& context, ov_status_e status) {
    std::string msg = context + " failed (ov_status=" + std::to_string(static_cast<int>(status));
    if (api.get_error_info != nullptr) {
        const char* info = api.get_error_info(status);
        if (info != nullptr && info[0] != '\0') {
            msg += " ";
            msg += info;
        }
    }
    msg += ")";
    if (api.get_last_err_msg != nullptr) {
        const char* last = api.get_last_err_msg();
        if (last != nullptr && last[0] != '\0') {
            msg += ": ";
            msg += last;
        }
    }
    return msg;
}

// 进程内唯一的 OpenVINO 运行时状态。退出时不释放 core 也不调用 ov_shutdown（插件不卸载，
// 退出阶段各动态库静态析构顺序不可控）。
struct RuntimeState {
    OvApi api;
    ov_core_t* core = nullptr;
    bool has_cpu = false;
    std::string library_path;
    std::string error;
};

RuntimeState initRuntime(const std::string& runtime_dir_override) {
    RuntimeState state;

    fs::path ov_dir;
    if (!runtime_dir_override.empty()) {
        ov_dir = fs::u8path(runtime_dir_override);
    } else {
        static const char kAnchor = 0;
        const std::string plugin_path = oi::modulePath(&kAnchor);
        if (plugin_path.empty()) {
            state.error = "failed to resolve plugin module path for infer.openvino";
            return state;
        }
        ov_dir = fs::u8path(plugin_path).parent_path() / "openvino";
    }

    const fs::path library_path = ov_dir / OI_OPENVINO_C_LIBRARY_NAME;
    state.library_path = library_path.u8string();

    void* handle = nullptr;
    const oi::Status load_st = oi::loadLibrary(state.library_path, &handle);
    if (!load_st.ok() || handle == nullptr) {
        state.error =
            "failed to load OpenVINO library '" + state.library_path + "': " + load_st.message();
        return state;
    }

    std::string missing_symbol;
    if (!resolveAllSymbols(handle, &state.api, &missing_symbol)) {
        state.error = "failed to resolve symbol '" + missing_symbol + "' in OpenVINO library '" +
                      state.library_path + "'";
        return state;
    }

    ov_version_t version{};
    const ov_status_e ver_st = state.api.get_openvino_version(&version);
    if (ver_st != OK) {
        state.error = formatOvError(
            state.api, "ov_get_openvino_version on '" + state.library_path + "'", ver_st);
        return state;
    }
    auto ver_guard = makeGuard([&] { state.api.version_free(&version); });
    const std::string build = version.buildNumber != nullptr ? version.buildNumber : "";
    const std::string expected_ver = OI_OPENVINO_VERSION;
    const bool ver_match = build.rfind(expected_ver, 0) == 0 &&
                           (build.size() == expected_ver.size() ||
                            build[expected_ver.size()] == '-' || build[expected_ver.size()] == '.');
    if (!ver_match) {
        state.error = "OpenVINO library '" + state.library_path + "' version '" + build +
                      "' does not start with expected '" + expected_ver + "'";
        return state;
    }

    ov_core_t* core = nullptr;
    const ov_status_e core_st = state.api.core_create(&core);
    if (core_st != OK || core == nullptr) {
        state.error =
            formatOvError(state.api, "ov_core_create on '" + state.library_path + "'", core_st);
        return state;
    }

    ov_available_devices_t devices{};
    const ov_status_e dev_st = state.api.core_get_available_devices(core, &devices);
    if (dev_st != OK) {
        state.error = formatOvError(
            state.api, "ov_core_get_available_devices on '" + state.library_path + "'", dev_st);
        // 失败的状态里不留 core（state.core 为空），这里释放，不泄漏。
        state.api.core_free(core);
        return state;
    }
    auto dev_guard = makeGuard([&] { state.api.available_devices_free(&devices); });

    bool has_cpu = false;
    for (std::size_t i = 0; i < devices.size; ++i) {
        if (devices.devices[i] != nullptr && std::string(devices.devices[i]) == "CPU") {
            has_cpu = true;
            break;
        }
    }

    state.core = core;
    state.has_cpu = has_cpu;
    return state;
}

// 运行库在进程里只初始化一次（加载动态库、创建 ov_core）：插件模式一份；指定目录的一份，按第一次
// 传进来的目录初始化，之后传别的目录也还是用第一次的（见 openvino_backend.h）。
const RuntimeState& getRuntime(const std::string& runtime_dir_override) {
    if (runtime_dir_override.empty()) {
        static const RuntimeState kPluginState = initRuntime("");
        return kPluginState;
    }
    static const RuntimeState kOverrideState = initRuntime(runtime_dir_override);
    return kOverrideState;
}

bool isSupportedElementType(ov_element_type_e type) {
    switch (type) {
        case F32:
        case F64:
        case I8:
        case U8:
        case I16:
        case U16:
        case I32:
        case I64:
        case BOOLEAN:
            return true;
        default:
            return false;
    }
}

std::string elementTypeName(ov_element_type_e type) {
    switch (type) {
        case DYNAMIC:
            return "dynamic";
        case BOOLEAN:
            return "bool";
        case BF16:
            return "bfloat16";
        case F16:
            return "float16";
        case F32:
            return "float";
        case F64:
            return "double";
        case I4:
            return "int4";
        case I8:
            return "int8";
        case I16:
            return "int16";
        case I32:
            return "int32";
        case I64:
            return "int64";
        case U1:
            return "u1";
        case U2:
            return "u2";
        case U3:
            return "u3";
        case U4:
            return "u4";
        case U6:
            return "u6";
        case U8:
            return "uint8";
        case U16:
            return "uint16";
        case U32:
            return "uint32";
        case U64:
            return "uint64";
        case STRING:
            return "string";
        default:
            return "type#" + std::to_string(static_cast<int>(type));
    }
}

// 严格解析非负十进制整数（不接受符号、空白和后缀字符）。
bool parseNonNegativeInt(const std::string& s, int* out) {
    if (s.empty()) return false;
    std::int64_t value = 0;
    constexpr std::int64_t kMax = std::numeric_limits<int>::max();
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + (c - '0');
        if (value > kMax) return false;
    }
    *out = static_cast<int>(value);
    return true;
}

// 把 ModelSpec::device 映射为 OpenVINO 设备名；"auto" 固定用 CPU（不启用 AUTO 插件）。
oi::Status parseDevice(const std::string& device, std::string* ov_device) {
    if (device == "auto" || device == "cpu") {
        *ov_device = "CPU";
        return oi::Status::Ok();
    }
    if (device == "gpu") {
        *ov_device = "GPU";
        return oi::Status::Ok();
    }
    if (device.rfind("gpu:", 0) == 0) {
        int index = 0;
        if (!parseNonNegativeInt(device.substr(4), &index)) {
            return {oi::StatusCode::kInvalidArgument,
                    "invalid gpu device index in '" + device + "'"};
        }
        *ov_device = "GPU." + std::to_string(index);
        return oi::Status::Ok();
    }
    return {oi::StatusCode::kInvalidArgument,
            "unsupported device '" + device +
                "'; infer.openvino supports \"auto\", \"cpu\", \"gpu\", or \"gpu:<n>\""};
}

bool hasCapabilityToken(const std::string& caps, const std::string& target) {
    std::size_t i = 0;
    while (i < caps.size()) {
        while (i < caps.size() &&
               !(std::isalnum(static_cast<unsigned char>(caps[i])) || caps[i] == '_')) {
            ++i;
        }
        const std::size_t start = i;
        while (i < caps.size() &&
               (std::isalnum(static_cast<unsigned char>(caps[i])) || caps[i] == '_')) {
            ++i;
        }
        if (i > start && caps.compare(start, i - start, target) == 0) return true;
    }
    return false;
}

bool deviceIsAvailable(const std::vector<std::string>& available, const std::string& ov_device) {
    for (const auto& d : available) {
        if (d == ov_device) return true;
        // 多块 Intel GPU 时列表里是 GPU.0 / GPU.1，用户写 "gpu"（GPU）应视为可用。
        if (ov_device == "GPU" && d.rfind("GPU.", 0) == 0) return true;
        // 单块 Intel GPU 时列表里是 GPU，用户写 "gpu:0"（GPU.0）应视为可用。
        if (ov_device == "GPU.0" && d == "GPU") return true;
    }
    return false;
}

std::string joinStrings(const std::vector<std::string>& items) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += ", ";
        out += items[i];
    }
    return out;
}

std::uint8_t* resizeScratch(std::vector<std::uint64_t>& scratch, std::size_t byte_count) {
    const std::size_t words =
        byte_count == 0 ? 1 : (byte_count + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t);
    scratch.resize(words);
    return reinterpret_cast<std::uint8_t*>(scratch.data());
}

// 四舍五入并截断到整型 T 的合法表示范围，避免越界转换产生未定义行为。
template <typename T>
T roundAndClampInt(double r) {
    const double lo = static_cast<double>(std::numeric_limits<T>::min());
    const double hi = static_cast<double>(std::numeric_limits<T>::max());
    if (r <= lo) return std::numeric_limits<T>::min();
    if (r >= hi) return std::numeric_limits<T>::max();
    return static_cast<T>(r);
}

template <>
std::int64_t roundAndClampInt<std::int64_t>(double r) {
    constexpr double kMinI64 = -9223372036854775808.0;
    constexpr double kMaxI64Exclusive = 9223372036854775808.0;
    if (r <= kMinI64) return std::numeric_limits<std::int64_t>::min();
    if (r >= kMaxI64Exclusive) return std::numeric_limits<std::int64_t>::max();
    return static_cast<std::int64_t>(r);
}

template <typename T>
oi::Status packIntegerInput(const std::string& name, const std::vector<float>& src,
                            std::vector<std::uint64_t>& scratch) {
    const std::size_t byte_count = src.size() * sizeof(T);
    std::uint8_t* dst = resizeScratch(scratch, byte_count);
    for (std::size_t k = 0; k < src.size(); ++k) {
        if (!std::isfinite(src[k])) {
            return {oi::StatusCode::kInvalidArgument,
                    "input '" + name + "' contains non-finite value for integer tensor"};
        }
        const T converted = roundAndClampInt<T>(std::round(static_cast<double>(src[k])));
        std::memcpy(dst + k * sizeof(T), &converted, sizeof(T));
    }
    return oi::Status::Ok();
}

oi::Status packConvertedInput(const std::string& name, ov_element_type_e elem_type,
                              const std::vector<float>& src, std::vector<std::uint64_t>& scratch) {
    switch (elem_type) {
        case F64: {
            const std::size_t byte_count = src.size() * sizeof(double);
            std::uint8_t* dst = resizeScratch(scratch, byte_count);
            for (std::size_t k = 0; k < src.size(); ++k) {
                const double v = static_cast<double>(src[k]);
                std::memcpy(dst + k * sizeof(double), &v, sizeof(double));
            }
            return oi::Status::Ok();
        }
        case I8:
            return packIntegerInput<std::int8_t>(name, src, scratch);
        case U8:
            return packIntegerInput<std::uint8_t>(name, src, scratch);
        case I16:
            return packIntegerInput<std::int16_t>(name, src, scratch);
        case U16:
            return packIntegerInput<std::uint16_t>(name, src, scratch);
        case I32:
            return packIntegerInput<std::int32_t>(name, src, scratch);
        case I64:
            return packIntegerInput<std::int64_t>(name, src, scratch);
        case BOOLEAN: {
            const std::size_t byte_count = src.size() * sizeof(bool);
            std::uint8_t* dst = resizeScratch(scratch, byte_count);
            for (std::size_t k = 0; k < src.size(); ++k) {
                const bool b = (src[k] != 0.0f);
                std::memcpy(dst + k * sizeof(bool), &b, sizeof(bool));
            }
            return oi::Status::Ok();
        }
        default:
            return {oi::StatusCode::kInvalidArgument, "model input '" + name +
                                                          "' has unsupported element type " +
                                                          elementTypeName(elem_type)};
    }
}

template <typename T>
void unpackToFloat(const void* data, std::size_t count, std::vector<float>& dst) {
    const auto* src = static_cast<const T*>(data);
    for (std::size_t k = 0; k < count; ++k) dst[k] = static_cast<float>(src[k]);
}

oi::Status validateInput(std::size_t index, const std::string& meta_name,
                         const std::vector<std::int64_t>& meta_shape, const oi::Tensor& in,
                         std::size_t* out_elements) {
    if (!in.name.empty() && in.name != meta_name) {
        return {oi::StatusCode::kInvalidArgument, "input #" + std::to_string(index) +
                                                      " name mismatch: expected '" + meta_name +
                                                      "', got '" + in.name + "'"};
    }
    if (in.shape.size() != meta_shape.size()) {
        return {oi::StatusCode::kInvalidArgument,
                "input '" + meta_name + "' rank mismatch: expected " +
                    std::to_string(meta_shape.size()) + ", got " + std::to_string(in.shape.size())};
    }
    bool has_zero = false;
    for (std::size_t d = 0; d < meta_shape.size(); ++d) {
        const std::int64_t actual = in.shape[d];
        const std::int64_t expected = meta_shape[d];
        if (actual < 0) {
            return {
                oi::StatusCode::kInvalidArgument,
                "input '" + meta_name + "' has negative dimension at axis " + std::to_string(d)};
        }
        if (expected >= 0 && actual != expected) {
            return {oi::StatusCode::kInvalidArgument,
                    "input '" + meta_name + "' dimension mismatch at axis " + std::to_string(d) +
                        ": expected " + std::to_string(expected) + ", got " +
                        std::to_string(actual)};
        }
        if (actual == 0) has_zero = true;
    }
    std::size_t total = has_zero ? 0 : 1;
    if (!has_zero) {
        for (std::int64_t dim : in.shape) {
            const std::uint64_t u = static_cast<std::uint64_t>(dim);
            if (u > std::numeric_limits<std::size_t>::max() / total) {
                return {oi::StatusCode::kInvalidArgument,
                        "input '" + meta_name + "' shape element count overflow"};
            }
            total *= static_cast<std::size_t>(u);
        }
    }
    if (in.data.size() != total) {
        return {oi::StatusCode::kInvalidArgument,
                "input '" + meta_name + "' data size mismatch: expected " + std::to_string(total) +
                    " element(s), got " + std::to_string(in.data.size())};
    }
    *out_elements = total;
    return oi::Status::Ok();
}

}  // namespace

OpenVinoBackend::OpenVinoBackend(std::string runtime_dir) : runtime_dir_(std::move(runtime_dir)) {}

OpenVinoBackend::~OpenVinoBackend() {
    if (!loaded_) return;
    try {
        const RuntimeState& rt = getRuntime(runtime_dir_);
        if (infer_request_ != nullptr && rt.api.infer_request_free != nullptr) {
            rt.api.infer_request_free(infer_request_);
            infer_request_ = nullptr;
        }
        if (compiled_model_ != nullptr && rt.api.compiled_model_free != nullptr) {
            rt.api.compiled_model_free(compiled_model_);
            compiled_model_ = nullptr;
        }
    } catch (...) {
    }
}

oi::BackendInfo OpenVinoBackend::info() const {
    oi::BackendInfo i;
    i.name = kBackendName;
    i.version = kBackendVersion;
    i.license = kBackendLicense;
    i.summary = "OpenVINO inference backend (CPU / Intel GPU)";
    i.priority = kBackendPriority;
    return i;
}

bool OpenVinoBackend::available() const {
    try {
        const RuntimeState& rt = getRuntime(runtime_dir_);
        return rt.core != nullptr && rt.has_cpu;
    } catch (...) {
        return false;
    }
}

oi::Status OpenVinoBackend::load(const oi::ModelSpec& spec) {
    try {
        if (loaded_) return {oi::StatusCode::kFailedPrecondition, "model is already loaded"};

        const RuntimeState& rt = getRuntime(runtime_dir_);
        if (rt.core == nullptr) return {oi::StatusCode::kUnavailable, rt.error};
        const OvApi& api = rt.api;

        // 1. 校验 precision / device / options 语法。
        if (spec.precision != "fp32" && spec.precision != "fp16") {
            return {oi::StatusCode::kInvalidArgument,
                    "unsupported precision '" + spec.precision +
                        "'; infer.openvino supports \"fp32\" or \"fp16\""};
        }

        std::string ov_device;
        oi::Status st = parseDevice(spec.device, &ov_device);
        if (!st.ok()) return st;

        int num_threads = 0;
        std::string cache_dir;
        for (const auto& kv : spec.options) {
            if (kv.first.rfind(kOptionPrefix, 0) != 0) continue;
            const std::string opt = kv.first.substr(kOptionPrefixLen);
            if (opt == "num_threads") {
                if (!parseNonNegativeInt(kv.second, &num_threads)) {
                    return {oi::StatusCode::kInvalidArgument,
                            "invalid option '" + kv.first + "': '" + kv.second +
                                "' (expected non-negative integer)"};
                }
            } else if (opt == "cache_dir") {
                cache_dir = kv.second;
            } else {
                return {oi::StatusCode::kInvalidArgument,
                        "unknown option '" + kv.first + "' for infer.openvino"};
            }
        }

        // 2. 校验模型文件路径。
        if (spec.onnx_path.empty()) {
            return {oi::StatusCode::kInvalidArgument, "onnx_path is empty"};
        }
        const fs::path model_path = fs::u8path(spec.onnx_path);
        std::error_code ec;
        if (!fs::exists(model_path, ec) || ec) {
            return {oi::StatusCode::kNotFound, "model file not found: " + spec.onnx_path};
        }
        if (!fs::is_regular_file(model_path, ec) || ec) {
            return {oi::StatusCode::kInvalidArgument,
                    "model path is not a regular file: " + spec.onnx_path};
        }

        // 3. 查询本机可用设备。
        ov_available_devices_t devices{};
        const ov_status_e dev_st = api.core_get_available_devices(rt.core, &devices);
        if (dev_st != OK) {
            return {oi::StatusCode::kUnavailable,
                    formatOvError(api, "ov_core_get_available_devices", dev_st)};
        }
        auto dev_guard = makeGuard([&] { api.available_devices_free(&devices); });

        std::vector<std::string> avail_list;
        avail_list.reserve(devices.size);
        for (std::size_t i = 0; i < devices.size; ++i) {
            if (devices.devices[i] != nullptr) avail_list.emplace_back(devices.devices[i]);
        }
        if (!deviceIsAvailable(avail_list, ov_device)) {
            return {oi::StatusCode::kUnavailable, "OpenVINO device '" + ov_device +
                                                      "' is not available (available devices: [" +
                                                      joinStrings(avail_list) + "])"};
        }

        // 4. 校验 fp16 设备能力并确定 INFERENCE_PRECISION_HINT。
        std::string precision_hint = "f32";
        if (spec.precision == "fp16") {
            char* caps_ptr = nullptr;
            const ov_status_e caps_st = api.core_get_property(
                rt.core, ov_device.c_str(), "OPTIMIZATION_CAPABILITIES", &caps_ptr);
            if (caps_st != OK || caps_ptr == nullptr) {
                return {
                    oi::StatusCode::kInvalidArgument,
                    formatOvError(api, "query OPTIMIZATION_CAPABILITIES for '" + ov_device + "'",
                                  caps_st)};
            }
            auto caps_guard = makeGuard([&] { api.free(caps_ptr); });
            const std::string caps = caps_ptr;
            if (!hasCapabilityToken(caps, "FP16")) {
                return {oi::StatusCode::kInvalidArgument,
                        "device '" + ov_device +
                            "' does not support fp16 (OPTIMIZATION_CAPABILITIES: " + caps + ")"};
            }
            precision_hint = "f16";
        }

        // 5. 读取 ONNX 模型（Windows 用宽字符接口支持中文路径）。
        ov_model_t* model = nullptr;
#if defined(_WIN32)
        const std::wstring wpath = model_path.wstring();
        const ov_status_e read_st = api.core_read_model(rt.core, wpath.c_str(), nullptr, &model);
#else
        const std::string u8path = model_path.u8string();
        const ov_status_e read_st = api.core_read_model(rt.core, u8path.c_str(), nullptr, &model);
#endif
        if (read_st != OK || model == nullptr) {
            const oi::StatusCode code = (read_st == NOT_FOUND) ? oi::StatusCode::kNotFound
                                                               : oi::StatusCode::kInvalidArgument;
            return {code, formatOvError(api, "read model '" + spec.onnx_path + "'", read_st)};
        }
        auto model_guard = makeGuard([&] { api.model_free(model); });

        // 6. 读取输入与输出描述（保持与模型文件一致的顺序）。
        auto collectPorts = [&](bool is_input, std::vector<TensorMeta>* metas,
                                std::vector<oi::TensorDesc>* descs) -> oi::Status {
            const char* kind = is_input ? "input" : "output";
            std::size_t count = 0;
            const ov_status_e sz_st = is_input ? api.model_inputs_size(model, &count)
                                               : api.model_outputs_size(model, &count);
            if (sz_st != OK) {
                return {oi::StatusCode::kInvalidArgument,
                        formatOvError(api, std::string("query model ") + kind + " count", sz_st)};
            }
            metas->reserve(count);
            descs->reserve(count);
            for (std::size_t i = 0; i < count; ++i) {
                ov_output_const_port_t* port = nullptr;
                const ov_status_e port_st = is_input
                                                ? api.model_const_input_by_index(model, i, &port)
                                                : api.model_const_output_by_index(model, i, &port);
                if (port_st != OK || port == nullptr) {
                    return {oi::StatusCode::kInvalidArgument,
                            formatOvError(
                                api, std::string("get model ") + kind + " #" + std::to_string(i),
                                port_st)};
                }
                auto port_guard = makeGuard([&] { api.output_const_port_free(port); });

                char* name_ptr = nullptr;
                const ov_status_e name_st = api.port_get_any_name(port, &name_ptr);
                std::string name;
                if (name_st == OK && name_ptr != nullptr) {
                    auto name_guard = makeGuard([&] { api.free(name_ptr); });
                    name = name_ptr;
                }

                ov_element_type_e elem_type = DYNAMIC;
                const ov_status_e type_st = api.port_get_element_type(port, &elem_type);
                if (type_st != OK) {
                    return {oi::StatusCode::kInvalidArgument,
                            formatOvError(
                                api, std::string("get element type of ") + kind + " '" + name + "'",
                                type_st)};
                }
                if (!isSupportedElementType(elem_type)) {
                    return {oi::StatusCode::kInvalidArgument,
                            std::string("model ") + kind + " '" + name +
                                "' has unsupported element type " + elementTypeName(elem_type)};
                }

                ov_partial_shape_t ps{};
                const ov_status_e ps_st = api.port_get_partial_shape(port, &ps);
                if (ps_st != OK) {
                    return {
                        oi::StatusCode::kInvalidArgument,
                        formatOvError(
                            api, std::string("get partial shape of ") + kind + " '" + name + "'",
                            ps_st)};
                }
                auto ps_guard = makeGuard([&] { api.partial_shape_free(&ps); });

                if (api.rank_is_dynamic(ps.rank) || ps.rank.min < 0) {
                    return {oi::StatusCode::kInvalidArgument,
                            std::string("model ") + kind + " '" + name + "' has dynamic rank"};
                }
                const auto rank = static_cast<std::size_t>(ps.rank.min);
                std::vector<std::int64_t> shape(rank, -1);
                for (std::size_t d = 0; d < rank; ++d) {
                    if (ps.dims == nullptr || api.dimension_is_dynamic(ps.dims[d]) ||
                        ps.dims[d].min < 0) {
                        shape[d] = -1;
                    } else {
                        shape[d] = ps.dims[d].min;
                    }
                }

                descs->push_back({name, shape});
                metas->push_back({std::move(name), std::move(shape), elem_type});
            }
            return oi::Status::Ok();
        };

        std::vector<TensorMeta> new_inputs;
        std::vector<oi::TensorDesc> new_input_descs;
        st = collectPorts(true, &new_inputs, &new_input_descs);
        if (!st.ok()) return st;

        std::vector<TensorMeta> new_outputs;
        std::vector<oi::TensorDesc> new_output_descs;
        st = collectPorts(false, &new_outputs, &new_output_descs);
        if (!st.ok()) return st;

        // 7. 组装编译属性并编译模型。必须显式设置 INFERENCE_PRECISION_HINT（fp32 -> f32）。
        std::vector<ov_property_t> props;
        props.push_back({"PERFORMANCE_HINT", "LATENCY"});
        props.push_back({"INFERENCE_PRECISION_HINT", precision_hint.c_str()});
        std::string num_threads_str;
        if (num_threads > 0) {
            num_threads_str = std::to_string(num_threads);
            props.push_back({"INFERENCE_NUM_THREADS", num_threads_str.c_str()});
        }
        if (!cache_dir.empty()) {
            props.push_back({"CACHE_DIR", cache_dir.c_str()});
        }

        ov_compiled_model_t* compiled = nullptr;
        const ov_status_e comp_st = api.core_compile_model_props(
            rt.core, model, ov_device.c_str(), props.size(), props.data(), &compiled);
        if (comp_st != OK || compiled == nullptr) {
            const oi::StatusCode code = (comp_st == PARAMETER_MISMATCH ||
                                         comp_st == INVALID_C_PARAM || comp_st == NOT_IMPLEMENTED)
                                            ? oi::StatusCode::kInvalidArgument
                                            : oi::StatusCode::kInternal;
            return {code, formatOvError(api, "compile model on '" + ov_device + "'", comp_st)};
        }
        auto comp_guard = makeGuard([&] { api.compiled_model_free(compiled); });

        // 8. 创建同步推理请求。
        ov_infer_request_t* request = nullptr;
        const ov_status_e req_st = api.create_infer_request(compiled, &request);
        if (req_st != OK || request == nullptr) {
            return {oi::StatusCode::kInternal,
                    formatOvError(api, "ov_compiled_model_create_infer_request", req_st)};
        }
        auto req_guard = makeGuard([&] { api.infer_request_free(request); });

        // 全部成功后提交状态。
        compiled_model_ = compiled;
        infer_request_ = request;
        input_metas_ = std::move(new_inputs);
        output_metas_ = std::move(new_outputs);
        input_descs_ = std::move(new_input_descs);
        output_descs_ = std::move(new_output_descs);
        input_scratch_.assign(input_metas_.size(), {});
        loaded_ = true;

        comp_guard.dismiss();
        req_guard.dismiss();
        return oi::Status::Ok();
    } catch (const std::exception& e) {
        return {oi::StatusCode::kInternal, e.what()};
    } catch (...) {
        return {oi::StatusCode::kInternal, "unknown exception in infer.openvino::load()"};
    }
}

std::vector<oi::TensorDesc> OpenVinoBackend::inputs() const { return input_descs_; }

std::vector<oi::TensorDesc> OpenVinoBackend::outputs() const { return output_descs_; }

oi::Status OpenVinoBackend::infer(const std::vector<oi::Tensor>& inputs,
                                  std::vector<oi::Tensor>* outputs) {
    try {
        if (!loaded_ || infer_request_ == nullptr) {
            return {oi::StatusCode::kFailedPrecondition, "model is not loaded"};
        }
        if (outputs == nullptr) {
            return {oi::StatusCode::kInvalidArgument, "outputs pointer is null"};
        }
        if (inputs.size() != input_metas_.size()) {
            return {oi::StatusCode::kInvalidArgument,
                    "expected " + std::to_string(input_metas_.size()) + " input(s), got " +
                        std::to_string(inputs.size())};
        }

        const RuntimeState& rt = getRuntime(runtime_dir_);
        const OvApi& api = rt.api;

        float empty_float_sentinel = 0.0f;
        std::vector<ov_tensor_t*> ov_inputs;
        ov_inputs.reserve(input_metas_.size());
        auto in_tensors_guard = makeGuard([&] {
            for (ov_tensor_t* t : ov_inputs) {
                if (t != nullptr) api.tensor_free(t);
            }
        });

        for (std::size_t i = 0; i < input_metas_.size(); ++i) {
            const TensorMeta& meta = input_metas_[i];
            const oi::Tensor& in = inputs[i];
            std::size_t expected_elements = 0;
            const oi::Status st = validateInput(i, meta.name, meta.shape, in, &expected_elements);
            if (!st.ok()) return st;

            void* host_ptr = nullptr;
            if (meta.elem_type == F32) {
                // float 输入零拷贝：直接包住调用方数据（OpenVINO 不会写输入缓冲）。
                host_ptr = in.data.empty() ? static_cast<void*>(&empty_float_sentinel)
                                           : static_cast<void*>(const_cast<float*>(in.data.data()));
            } else {
                const oi::Status pack_st =
                    packConvertedInput(meta.name, meta.elem_type, in.data, input_scratch_[i]);
                if (!pack_st.ok()) return pack_st;
                host_ptr = input_scratch_[i].data();
            }

            ov_shape_t shape{0, nullptr};
            bool shape_allocated = false;
            auto shape_guard = makeGuard([&] {
                if (shape_allocated) api.shape_free(&shape);
            });
            if (!in.shape.empty()) {
                const ov_status_e sh_st = api.shape_create(
                    static_cast<std::int64_t>(in.shape.size()), in.shape.data(), &shape);
                if (sh_st != OK) {
                    return {
                        oi::StatusCode::kInternal,
                        formatOvError(api, "ov_shape_create for input '" + meta.name + "'", sh_st)};
                }
                shape_allocated = true;
            }

            ov_tensor_t* tensor = nullptr;
            const ov_status_e t_st =
                api.tensor_create_from_host_ptr(meta.elem_type, shape, host_ptr, &tensor);
            if (t_st != OK || tensor == nullptr) {
                return {oi::StatusCode::kInternal,
                        formatOvError(api, "create input tensor '" + meta.name + "'", t_st)};
            }
            ov_inputs.push_back(tensor);

            const ov_status_e set_st = api.set_input_tensor_by_index(infer_request_, i, tensor);
            if (set_st != OK) {
                const oi::StatusCode code = (set_st == PARAMETER_MISMATCH ||
                                             set_st == INVALID_C_PARAM || set_st == OUT_OF_BOUNDS)
                                                ? oi::StatusCode::kInvalidArgument
                                                : oi::StatusCode::kInternal;
                return {code, formatOvError(api, "set input tensor '" + meta.name + "'", set_st)};
            }
        }

        const ov_status_e infer_st = api.infer(infer_request_);
        if (infer_st != OK) {
            const oi::StatusCode code =
                (infer_st == PARAMETER_MISMATCH || infer_st == INVALID_C_PARAM)
                    ? oi::StatusCode::kInvalidArgument
                    : oi::StatusCode::kInternal;
            return {code, formatOvError(api, "ov_infer_request_infer", infer_st)};
        }

        // 先校验所有输出的元数据与指针，全部无误后再原地写入 *outputs。
        const std::size_t out_count = output_metas_.size();
        std::vector<ov_tensor_t*> ov_outputs(out_count, nullptr);
        auto out_tensors_guard = makeGuard([&] {
            for (ov_tensor_t* t : ov_outputs) {
                if (t != nullptr) api.tensor_free(t);
            }
        });
        std::vector<ov_element_type_e> out_types(out_count, DYNAMIC);
        std::vector<std::vector<std::int64_t>> out_shapes(out_count);
        std::vector<std::size_t> out_sizes(out_count, 0);
        std::vector<const void*> out_ptrs(out_count, nullptr);

        for (std::size_t i = 0; i < out_count; ++i) {
            const std::string& name = output_metas_[i].name;
            const ov_status_e get_st =
                api.get_output_tensor_by_index(infer_request_, i, &ov_outputs[i]);
            if (get_st != OK || ov_outputs[i] == nullptr) {
                return {oi::StatusCode::kInternal,
                        formatOvError(api, "get output tensor '" + name + "'", get_st)};
            }

            const ov_status_e type_st = api.tensor_get_element_type(ov_outputs[i], &out_types[i]);
            if (type_st != OK) {
                return {oi::StatusCode::kInternal,
                        formatOvError(api, "get element type of output '" + name + "'", type_st)};
            }
            if (!isSupportedElementType(out_types[i])) {
                return {oi::StatusCode::kInvalidArgument, "model output '" + name +
                                                              "' has unsupported element type " +
                                                              elementTypeName(out_types[i])};
            }

            ov_shape_t shape{};
            const ov_status_e sh_st = api.tensor_get_shape(ov_outputs[i], &shape);
            if (sh_st != OK) {
                return {oi::StatusCode::kInternal,
                        formatOvError(api, "get shape of output '" + name + "'", sh_st)};
            }
            auto sh_guard = makeGuard([&] { api.shape_free(&shape); });
            if (shape.rank < 0 || (shape.rank > 0 && shape.dims == nullptr)) {
                return {oi::StatusCode::kInternal,
                        "output '" + name + "' reported invalid tensor shape"};
            }
            if (shape.rank > 0) {
                out_shapes[i].assign(shape.dims, shape.dims + shape.rank);
            } else {
                out_shapes[i].clear();
            }

            const ov_status_e sz_st = api.tensor_get_size(ov_outputs[i], &out_sizes[i]);
            if (sz_st != OK) {
                return {oi::StatusCode::kInternal,
                        formatOvError(api, "get element count of output '" + name + "'", sz_st)};
            }
            if (out_sizes[i] > 0) {
                void* data_ptr = nullptr;
                const ov_status_e data_st = api.tensor_data(ov_outputs[i], &data_ptr);
                if (data_st != OK || data_ptr == nullptr) {
                    return {
                        oi::StatusCode::kInternal,
                        formatOvError(api, "get data pointer of output '" + name + "'", data_st)};
                }
                out_ptrs[i] = data_ptr;
            }
        }

        // 原地复用 *outputs 内部缓冲，容量够时不重新分配。
        outputs->resize(out_count);
        for (std::size_t i = 0; i < out_count; ++i) {
            oi::Tensor& dst = (*outputs)[i];
            dst.name = output_metas_[i].name;
            dst.shape.assign(out_shapes[i].begin(), out_shapes[i].end());
            const std::size_t count = out_sizes[i];
            dst.data.resize(count);
            if (count == 0) continue;

            const void* src = out_ptrs[i];
            switch (out_types[i]) {
                case F32:
                    std::memcpy(dst.data.data(), src, count * sizeof(float));
                    break;
                case F64:
                    unpackToFloat<double>(src, count, dst.data);
                    break;
                case I8:
                    unpackToFloat<std::int8_t>(src, count, dst.data);
                    break;
                case U8:
                    unpackToFloat<std::uint8_t>(src, count, dst.data);
                    break;
                case I16:
                    unpackToFloat<std::int16_t>(src, count, dst.data);
                    break;
                case U16:
                    unpackToFloat<std::uint16_t>(src, count, dst.data);
                    break;
                case I32:
                    unpackToFloat<std::int32_t>(src, count, dst.data);
                    break;
                case I64:
                    unpackToFloat<std::int64_t>(src, count, dst.data);
                    break;
                case BOOLEAN: {
                    const auto* bsrc = static_cast<const bool*>(src);
                    for (std::size_t k = 0; k < count; ++k) dst.data[k] = bsrc[k] ? 1.0f : 0.0f;
                    break;
                }
                default:
                    return {oi::StatusCode::kInternal, "unexpected output element type"};
            }
        }
        return oi::Status::Ok();
    } catch (const std::exception& e) {
        return {oi::StatusCode::kInternal, e.what()};
    } catch (...) {
        return {oi::StatusCode::kInternal, "unknown exception in infer.openvino::infer()"};
    }
}

oi::Status OpenVinoBackend::getCompiledProperty(const std::string& key, std::string* value) const {
    try {
        if (!loaded_ || compiled_model_ == nullptr) {
            return {oi::StatusCode::kFailedPrecondition, "model is not loaded"};
        }
        if (value == nullptr) {
            return {oi::StatusCode::kInvalidArgument, "value pointer is null"};
        }
        const RuntimeState& rt = getRuntime(runtime_dir_);
        char* raw = nullptr;
        const ov_status_e st =
            rt.api.compiled_model_get_property(compiled_model_, key.c_str(), &raw);
        if (st != OK || raw == nullptr) {
            return {oi::StatusCode::kInternal,
                    formatOvError(rt.api, "ov_compiled_model_get_property('" + key + "')", st)};
        }
        auto guard = makeGuard([&] { rt.api.free(raw); });
        *value = raw;
        return oi::Status::Ok();
    } catch (const std::exception& e) {
        return {oi::StatusCode::kInternal, e.what()};
    } catch (...) {
        return {oi::StatusCode::kInternal, "unknown exception in getCompiledProperty()"};
    }
}

}  // namespace infer_openvino
}  // namespace oi
