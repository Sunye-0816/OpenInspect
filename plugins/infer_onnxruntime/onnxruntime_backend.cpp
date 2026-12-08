// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// ONNX Runtime 推理后端插件 infer.onnxruntime（仅 CPU 执行提供器）。
// 不在链接时依赖 ONNX Runtime：首次检查可用性或加载模型时先设置 ORT_DISABLE_TELEMETRY=1，
// 再按完整路径加载插件旁边 onnxruntime/ 目录里的动态库，并用 Ort::InitApi 初始化 C++ 接口。
#include <onnxruntime_cxx_api.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "oi/inference.h"
#include "oi/platform.h"
#include "oi/plugin_api.h"

namespace fs = std::filesystem;

namespace {

static_assert(sizeof(bool) == 1, "ONNX Runtime bool tensor expects 1-byte bool");

constexpr char kBackendName[] = "infer.onnxruntime";
constexpr char kBackendVersion[] = "0.1.0";
constexpr int kBackendPriority = 100;
constexpr char kBackendLicense[] =
    "MIT AND Apache-2.0 AND BSD-2-Clause AND BSD-3-Clause AND BSL-1.0 AND MPL-2.0 AND Zlib AND "
    "curl AND blessing";
constexpr char kOptionPrefix[] = "onnxruntime.";
constexpr std::size_t kOptionPrefixLen = sizeof(kOptionPrefix) - 1;

// 进程内唯一的 ONNX Runtime 状态。通过 std::unique_ptr 持有 Ort::Env，确保初始化失败时
// 析构不会在 Ort::InitApi 之前调用 OrtRelease。
struct RuntimeState {
    const OrtApi* api = nullptr;
    std::unique_ptr<Ort::Env> env;
    std::string error;
};

RuntimeState initRuntime() {
    RuntimeState state;

    // 官方预编译包默认开启遥测，必须在加载动态库之前关闭。
    const oi::Status env_st = oi::setEnvironmentVariable("ORT_DISABLE_TELEMETRY", "1");
    if (!env_st.ok()) {
        state.error = "failed to set ORT_DISABLE_TELEMETRY=1 before loading ONNX Runtime: " +
                      env_st.message();
        return state;
    }

    static const char kAnchor = 0;
    const std::string plugin_path = oi::modulePath(&kAnchor);
    if (plugin_path.empty()) {
        state.error = "failed to resolve plugin module path for infer.onnxruntime";
        return state;
    }

    const fs::path library_path =
        fs::u8path(plugin_path).parent_path() / "onnxruntime" / OI_ONNXRUNTIME_LIBRARY_NAME;
    const std::string library_utf8 = library_path.u8string();

    void* handle = nullptr;
    const oi::Status load_st = oi::loadLibrary(library_utf8, &handle);
    if (!load_st.ok() || handle == nullptr) {
        state.error =
            "failed to load ONNX Runtime library '" + library_utf8 + "': " + load_st.message();
        return state;
    }

    void* symbol = oi::findSymbol(handle, "OrtGetApiBase");
    if (symbol == nullptr) {
        state.error = "failed to find symbol 'OrtGetApiBase' in '" + library_utf8 + "'";
        return state;
    }

    using GetApiBaseFn = const OrtApiBase*(ORT_API_CALL*)();
    const OrtApiBase* base = reinterpret_cast<GetApiBaseFn>(symbol)();
    if (base == nullptr) {
        state.error = "OrtGetApiBase() returned null in '" + library_utf8 + "'";
        return state;
    }

    const OrtApi* api = base->GetApi(ORT_API_VERSION);
    if (api == nullptr) {
        const char* ver = base->GetVersionString != nullptr ? base->GetVersionString() : nullptr;
        state.error = "ONNX Runtime library '" + library_utf8 + "' (version " +
                      std::string(ver != nullptr ? ver : "unknown") +
                      ") does not support ORT_API_VERSION " + std::to_string(ORT_API_VERSION);
        return state;
    }

    Ort::InitApi(api);
    try {
        state.env = std::make_unique<Ort::Env>(ORT_LOGGING_LEVEL_WARNING, "OpenInspect");
        state.api = api;
    } catch (const std::exception& e) {
        state.env.reset();
        state.error = "failed to initialize ONNX Runtime from '" + library_utf8 + "': " + e.what();
    } catch (...) {
        state.env.reset();
        state.error =
            "failed to initialize ONNX Runtime from '" + library_utf8 + "': unknown error";
    }
    return state;
}

const RuntimeState& runtime() {
    static const RuntimeState state = initRuntime();
    return state;
}

bool isSupportedElementType(ONNXTensorElementDataType type) {
    switch (type) {
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT:
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_DOUBLE:
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT8:
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8:
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT16:
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT16:
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32:
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64:
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL:
            return true;
        default:
            return false;
    }
}

std::string elementTypeName(ONNXTensorElementDataType type) {
    static constexpr struct {
        ONNXTensorElementDataType type;
        const char* name;
    } kNames[] = {
        {ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED, "undefined"},
        {ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, "float"},
        {ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8, "uint8"},
        {ONNX_TENSOR_ELEMENT_DATA_TYPE_INT8, "int8"},
        {ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT16, "uint16"},
        {ONNX_TENSOR_ELEMENT_DATA_TYPE_INT16, "int16"},
        {ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32, "int32"},
        {ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64, "int64"},
        {ONNX_TENSOR_ELEMENT_DATA_TYPE_STRING, "string"},
        {ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL, "bool"},
        {ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16, "float16"},
        {ONNX_TENSOR_ELEMENT_DATA_TYPE_DOUBLE, "double"},
        {ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT32, "uint32"},
        {ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT64, "uint64"},
        {ONNX_TENSOR_ELEMENT_DATA_TYPE_BFLOAT16, "bfloat16"},
    };
    for (const auto& item : kNames) {
        if (item.type == type) return item.name;
    }
    return "type#" + std::to_string(static_cast<int>(type));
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

bool parseGraphOptimization(const std::string& s, GraphOptimizationLevel* out) {
    if (s == "disable") {
        *out = GraphOptimizationLevel::ORT_DISABLE_ALL;
    } else if (s == "basic") {
        *out = GraphOptimizationLevel::ORT_ENABLE_BASIC;
    } else if (s == "extended") {
        *out = GraphOptimizationLevel::ORT_ENABLE_EXTENDED;
    } else if (s == "all") {
        *out = GraphOptimizationLevel::ORT_ENABLE_ALL;
    } else {
        return false;
    }
    return true;
}

oi::Status statusFromLoadException(const Ort::Exception& e) {
    switch (e.GetOrtErrorCode()) {
        case ORT_NO_SUCHFILE:
        case ORT_NOT_FOUND:
            return {oi::StatusCode::kNotFound, e.what()};
        case ORT_INVALID_PROTOBUF:
        case ORT_INVALID_GRAPH:
        case ORT_INVALID_ARGUMENT:
        case ORT_FAIL:
        case ORT_NO_MODEL:
        case ORT_NOT_IMPLEMENTED:
            return {oi::StatusCode::kInvalidArgument, e.what()};
        default:
            return {oi::StatusCode::kInternal, e.what()};
    }
}

oi::Status statusFromInferException(const Ort::Exception& e) {
    switch (e.GetOrtErrorCode()) {
        case ORT_INVALID_ARGUMENT:
            return {oi::StatusCode::kInvalidArgument, e.what()};
        case ORT_MODEL_LOADED:
            return {oi::StatusCode::kFailedPrecondition, e.what()};
        default:
            return {oi::StatusCode::kInternal, e.what()};
    }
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
    // 2^63 在 IEEE 754 double 中精确可表示，INT64_MAX 转 double 会向上舍入为 2^63。
    constexpr double kMinI64 = -9223372036854775808.0;
    constexpr double kMaxI64Exclusive = 9223372036854775808.0;
    if (r <= kMinI64) return std::numeric_limits<std::int64_t>::min();
    if (r >= kMaxI64Exclusive) return std::numeric_limits<std::int64_t>::max();
    return static_cast<std::int64_t>(r);
}

template <typename T>
oi::Status packIntegerInput(const std::string& name, const std::vector<float>& src,
                            std::vector<std::uint64_t>& scratch, std::size_t* out_byte_count) {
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
    *out_byte_count = byte_count;
    return oi::Status::Ok();
}

template <typename T>
void unpackToFloat(const Ort::Value& val, std::size_t count, std::vector<float>& dst) {
    const T* src = val.GetTensorData<T>();
    for (std::size_t k = 0; k < count; ++k) dst[k] = static_cast<float>(src[k]);
}

struct TensorMeta {
    std::string name;
    std::vector<std::int64_t> shape;  // 动态维度记为 -1
    ONNXTensorElementDataType elem_type = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
};

oi::Status collectTensorMetas(const Ort::Session& session, bool is_input,
                              std::vector<TensorMeta>* metas, std::vector<oi::TensorDesc>* descs) {
    Ort::AllocatorWithDefaultOptions allocator;
    const char* kind = is_input ? "input" : "output";
    const std::size_t count = is_input ? session.GetInputCount() : session.GetOutputCount();
    metas->reserve(count);
    descs->reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const Ort::AllocatedStringPtr name_ptr = is_input
                                                     ? session.GetInputNameAllocated(i, allocator)
                                                     : session.GetOutputNameAllocated(i, allocator);
        const std::string name = name_ptr ? name_ptr.get() : "";
        const Ort::TypeInfo type_info =
            is_input ? session.GetInputTypeInfo(i) : session.GetOutputTypeInfo(i);
        if (type_info.GetONNXType() != ONNX_TYPE_TENSOR) {
            return {oi::StatusCode::kInvalidArgument,
                    std::string("model ") + kind + " '" + name + "' is not a tensor"};
        }
        const Ort::ConstTensorTypeAndShapeInfo tensor_info = type_info.GetTensorTypeAndShapeInfo();
        const ONNXTensorElementDataType elem_type = tensor_info.GetElementType();
        if (!isSupportedElementType(elem_type)) {
            return {oi::StatusCode::kInvalidArgument, std::string("model ") + kind + " '" + name +
                                                          "' has unsupported element type " +
                                                          elementTypeName(elem_type)};
        }
        std::vector<std::int64_t> shape = tensor_info.GetShape();
        for (std::int64_t& dim : shape) {
            if (dim < 0) dim = -1;
        }
        descs->push_back({name, shape});
        metas->push_back({name, std::move(shape), elem_type});
    }
    return oi::Status::Ok();
}

oi::Status validateInput(std::size_t index, const TensorMeta& meta, const oi::Tensor& in,
                         std::size_t* out_elements) {
    if (!in.name.empty() && in.name != meta.name) {
        return {oi::StatusCode::kInvalidArgument, "input #" + std::to_string(index) +
                                                      " name mismatch: expected '" + meta.name +
                                                      "', got '" + in.name + "'"};
    }
    if (in.shape.size() != meta.shape.size()) {
        return {oi::StatusCode::kInvalidArgument,
                "input '" + meta.name + "' rank mismatch: expected " +
                    std::to_string(meta.shape.size()) + ", got " + std::to_string(in.shape.size())};
    }
    bool has_zero = false;
    for (std::size_t d = 0; d < meta.shape.size(); ++d) {
        const std::int64_t actual = in.shape[d];
        const std::int64_t expected = meta.shape[d];
        if (actual < 0) {
            return {
                oi::StatusCode::kInvalidArgument,
                "input '" + meta.name + "' has negative dimension at axis " + std::to_string(d)};
        }
        if (expected >= 0 && actual != expected) {
            return {oi::StatusCode::kInvalidArgument,
                    "input '" + meta.name + "' dimension mismatch at axis " + std::to_string(d) +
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
                        "input '" + meta.name + "' shape element count overflow"};
            }
            total *= static_cast<std::size_t>(u);
        }
    }
    if (in.data.size() != total) {
        return {oi::StatusCode::kInvalidArgument,
                "input '" + meta.name + "' data size mismatch: expected " + std::to_string(total) +
                    " element(s), got " + std::to_string(in.data.size())};
    }
    *out_elements = total;
    return oi::Status::Ok();
}

oi::Status packConvertedInput(const TensorMeta& meta, const oi::Tensor& in,
                              std::vector<std::uint64_t>& scratch, std::size_t* out_byte_count) {
    switch (meta.elem_type) {
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_DOUBLE: {
            *out_byte_count = in.data.size() * sizeof(double);
            std::uint8_t* dst = resizeScratch(scratch, *out_byte_count);
            for (std::size_t k = 0; k < in.data.size(); ++k) {
                const double v = static_cast<double>(in.data[k]);
                std::memcpy(dst + k * sizeof(double), &v, sizeof(double));
            }
            return oi::Status::Ok();
        }
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT8:
            return packIntegerInput<std::int8_t>(meta.name, in.data, scratch, out_byte_count);
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8:
            return packIntegerInput<std::uint8_t>(meta.name, in.data, scratch, out_byte_count);
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT16:
            return packIntegerInput<std::int16_t>(meta.name, in.data, scratch, out_byte_count);
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT16:
            return packIntegerInput<std::uint16_t>(meta.name, in.data, scratch, out_byte_count);
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32:
            return packIntegerInput<std::int32_t>(meta.name, in.data, scratch, out_byte_count);
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64:
            return packIntegerInput<std::int64_t>(meta.name, in.data, scratch, out_byte_count);
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL: {
            *out_byte_count = in.data.size() * sizeof(bool);
            std::uint8_t* dst = resizeScratch(scratch, *out_byte_count);
            for (std::size_t k = 0; k < in.data.size(); ++k) {
                const bool b = (in.data[k] != 0.0f);
                std::memcpy(dst + k * sizeof(bool), &b, sizeof(bool));
            }
            return oi::Status::Ok();
        }
        default:
            return {oi::StatusCode::kInvalidArgument, "model input '" + meta.name +
                                                          "' has unsupported element type " +
                                                          elementTypeName(meta.elem_type)};
    }
}

class OnnxRuntimeBackend : public oi::IInferenceBackend {
public:
    oi::BackendInfo info() const override {
        oi::BackendInfo i;
        i.name = kBackendName;
        i.version = kBackendVersion;
        i.license = kBackendLicense;
        i.summary = "ONNX Runtime CPU inference backend";
        i.priority = kBackendPriority;
        return i;
    }

    bool available() const override {
        try {
            return runtime().api != nullptr;
        } catch (...) {
            return false;
        }
    }

    oi::Status load(const oi::ModelSpec& spec) override {
        try {
            if (loaded_) return {oi::StatusCode::kFailedPrecondition, "model is already loaded"};

            const RuntimeState& rt = runtime();
            if (rt.api == nullptr) return {oi::StatusCode::kUnavailable, rt.error};

            if (spec.precision != "fp32") {
                return {oi::StatusCode::kInvalidArgument,
                        "unsupported precision '" + spec.precision +
                            "'; infer.onnxruntime only supports \"fp32\""};
            }
            if (spec.device != "auto" && spec.device != "cpu") {
                return {oi::StatusCode::kInvalidArgument,
                        "unsupported device '" + spec.device +
                            "'; infer.onnxruntime only supports \"auto\" or \"cpu\""};
            }

            int intra_op_threads = 0;
            GraphOptimizationLevel graph_opt = GraphOptimizationLevel::ORT_ENABLE_ALL;
            for (const auto& kv : spec.options) {
                if (kv.first.rfind(kOptionPrefix, 0) != 0) continue;
                const std::string opt = kv.first.substr(kOptionPrefixLen);
                if (opt == "intra_op_threads") {
                    if (!parseNonNegativeInt(kv.second, &intra_op_threads)) {
                        return {oi::StatusCode::kInvalidArgument,
                                "invalid option '" + kv.first + "': '" + kv.second +
                                    "' (expected non-negative integer)"};
                    }
                } else if (opt == "graph_optimization") {
                    if (!parseGraphOptimization(kv.second, &graph_opt)) {
                        return {oi::StatusCode::kInvalidArgument,
                                "invalid option '" + kv.first + "': '" + kv.second +
                                    "' (expected disable, basic, extended, or all)"};
                    }
                } else {
                    return {oi::StatusCode::kInvalidArgument,
                            "unknown option '" + kv.first + "' for infer.onnxruntime"};
                }
            }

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

            Ort::SessionOptions session_options;
            session_options.SetGraphOptimizationLevel(graph_opt);
            session_options.SetIntraOpNumThreads(intra_op_threads);

#if defined(_WIN32)
            const std::wstring ort_path = model_path.wstring();
#else
            const std::string ort_path = model_path.string();
#endif
            auto session =
                std::make_unique<Ort::Session>(*rt.env, ort_path.c_str(), session_options);

            std::vector<TensorMeta> new_inputs;
            std::vector<oi::TensorDesc> new_input_descs;
            oi::Status st = collectTensorMetas(*session, true, &new_inputs, &new_input_descs);
            if (!st.ok()) return st;

            std::vector<TensorMeta> new_outputs;
            std::vector<oi::TensorDesc> new_output_descs;
            st = collectTensorMetas(*session, false, &new_outputs, &new_output_descs);
            if (!st.ok()) return st;

            auto cpu_mem = std::make_unique<Ort::MemoryInfo>(
                Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault));

            session_ = std::move(session);
            cpu_memory_info_ = std::move(cpu_mem);
            input_metas_ = std::move(new_inputs);
            output_metas_ = std::move(new_outputs);
            input_descs_ = std::move(new_input_descs);
            output_descs_ = std::move(new_output_descs);

            input_name_ptrs_.clear();
            input_name_ptrs_.reserve(input_metas_.size());
            for (const auto& m : input_metas_) input_name_ptrs_.push_back(m.name.c_str());

            output_name_ptrs_.clear();
            output_name_ptrs_.reserve(output_metas_.size());
            for (const auto& m : output_metas_) output_name_ptrs_.push_back(m.name.c_str());

            input_scratch_.assign(input_metas_.size(), {});
            loaded_ = true;
            return oi::Status::Ok();
        } catch (const Ort::Exception& e) {
            return statusFromLoadException(e);
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        } catch (...) {
            return {oi::StatusCode::kInternal, "unknown exception in load()"};
        }
    }

    std::vector<oi::TensorDesc> inputs() const override { return input_descs_; }
    std::vector<oi::TensorDesc> outputs() const override { return output_descs_; }

    oi::Status infer(const std::vector<oi::Tensor>& inputs,
                     std::vector<oi::Tensor>* outputs) override {
        try {
            if (!loaded_ || !session_) {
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

            float empty_float_sentinel = 0.0f;
            std::vector<Ort::Value> ort_inputs;
            ort_inputs.reserve(input_metas_.size());

            for (std::size_t i = 0; i < input_metas_.size(); ++i) {
                const TensorMeta& meta = input_metas_[i];
                const oi::Tensor& in = inputs[i];
                std::size_t expected_elements = 0;
                const oi::Status st = validateInput(i, meta, in, &expected_elements);
                if (!st.ok()) return st;

                const std::int64_t* shape_ptr = in.shape.empty() ? nullptr : in.shape.data();
                const std::size_t shape_len = in.shape.size();

                if (meta.elem_type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
                    // float 输入零拷贝：直接引用调用方缓冲区。
                    float* ptr = in.data.empty() ? &empty_float_sentinel
                                                 : const_cast<float*>(in.data.data());
                    ort_inputs.push_back(Ort::Value::CreateTensor<float>(
                        *cpu_memory_info_, ptr, expected_elements, shape_ptr, shape_len));
                    continue;
                }

                std::size_t byte_count = 0;
                const oi::Status pack_st =
                    packConvertedInput(meta, in, input_scratch_[i], &byte_count);
                if (!pack_st.ok()) return pack_st;
                ort_inputs.push_back(
                    Ort::Value::CreateTensor(*cpu_memory_info_, input_scratch_[i].data(),
                                             byte_count, shape_ptr, shape_len, meta.elem_type));
            }

            Ort::RunOptions run_options;
            std::vector<Ort::Value> ort_outputs = session_->Run(
                run_options, input_name_ptrs_.empty() ? nullptr : input_name_ptrs_.data(),
                ort_inputs.empty() ? nullptr : ort_inputs.data(), ort_inputs.size(),
                output_name_ptrs_.empty() ? nullptr : output_name_ptrs_.data(),
                output_name_ptrs_.size());

            if (ort_outputs.size() != output_metas_.size()) {
                return {oi::StatusCode::kInternal, "ONNX Runtime returned unexpected output count"};
            }

            // 先检查所有输出的类型，确认无误后再原地写入 *outputs。
            std::vector<ONNXTensorElementDataType> out_types(ort_outputs.size());
            std::vector<std::vector<std::int64_t>> out_shapes(ort_outputs.size());
            std::vector<std::size_t> out_counts(ort_outputs.size());
            for (std::size_t i = 0; i < ort_outputs.size(); ++i) {
                if (!ort_outputs[i].IsTensor()) {
                    return {oi::StatusCode::kInternal,
                            "model output '" + output_metas_[i].name + "' is not a tensor"};
                }
                const Ort::TensorTypeAndShapeInfo info = ort_outputs[i].GetTensorTypeAndShapeInfo();
                const ONNXTensorElementDataType elem_type = info.GetElementType();
                if (!isSupportedElementType(elem_type)) {
                    return {oi::StatusCode::kInvalidArgument,
                            "model output '" + output_metas_[i].name +
                                "' has unsupported element type " + elementTypeName(elem_type)};
                }
                out_types[i] = elem_type;
                out_shapes[i] = info.GetShape();
                out_counts[i] = info.GetElementCount();
            }

            // 原地调整大小并用 resize / assign 复用已有容量，避免热路径反复分配内存。
            outputs->resize(output_metas_.size());
            for (std::size_t i = 0; i < output_metas_.size(); ++i) {
                oi::Tensor& dst = (*outputs)[i];
                dst.name = output_metas_[i].name;
                dst.shape.assign(out_shapes[i].begin(), out_shapes[i].end());
                const std::size_t count = out_counts[i];
                dst.data.resize(count);
                if (count == 0) continue;

                const Ort::Value& val = ort_outputs[i];
                switch (out_types[i]) {
                    case ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT:
                        std::memcpy(dst.data.data(), val.GetTensorData<float>(),
                                    count * sizeof(float));
                        break;
                    case ONNX_TENSOR_ELEMENT_DATA_TYPE_DOUBLE:
                        unpackToFloat<double>(val, count, dst.data);
                        break;
                    case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT8:
                        unpackToFloat<std::int8_t>(val, count, dst.data);
                        break;
                    case ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8:
                        unpackToFloat<std::uint8_t>(val, count, dst.data);
                        break;
                    case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT16:
                        unpackToFloat<std::int16_t>(val, count, dst.data);
                        break;
                    case ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT16:
                        unpackToFloat<std::uint16_t>(val, count, dst.data);
                        break;
                    case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32:
                        unpackToFloat<std::int32_t>(val, count, dst.data);
                        break;
                    case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64:
                        unpackToFloat<std::int64_t>(val, count, dst.data);
                        break;
                    case ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL: {
                        const bool* src = val.GetTensorData<bool>();
                        for (std::size_t k = 0; k < count; ++k) dst.data[k] = src[k] ? 1.0f : 0.0f;
                        break;
                    }
                    default:
                        return {oi::StatusCode::kInternal, "unexpected output element type"};
                }
            }
            return oi::Status::Ok();
        } catch (const Ort::Exception& e) {
            return statusFromInferException(e);
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        } catch (...) {
            return {oi::StatusCode::kInternal, "unknown exception in infer()"};
        }
    }

private:
    bool loaded_ = false;
    // 用 unique_ptr 持有，保证工厂函数构造和析构未加载实例时不触碰 OrtApi。
    std::unique_ptr<Ort::Session> session_;
    std::unique_ptr<Ort::MemoryInfo> cpu_memory_info_;
    std::vector<TensorMeta> input_metas_;
    std::vector<TensorMeta> output_metas_;
    std::vector<oi::TensorDesc> input_descs_;
    std::vector<oi::TensorDesc> output_descs_;
    std::vector<const char*> input_name_ptrs_;
    std::vector<const char*> output_name_ptrs_;
    std::vector<std::vector<std::uint64_t>> input_scratch_;
};

std::unique_ptr<oi::IInferenceBackend> createBackend() {
    return std::make_unique<OnnxRuntimeBackend>();
}

}  // namespace

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* r, oi::Status* s) {
    *s = r->addBackend(&createBackend);
}
