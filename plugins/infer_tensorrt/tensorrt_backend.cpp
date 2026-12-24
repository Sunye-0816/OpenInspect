// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "tensorrt_backend.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <system_error>
#include <utility>

#include "engine_cache.h"

namespace fs = std::filesystem;

namespace oi {
namespace infer_tensorrt {
namespace {

constexpr char kOptionPrefix[] = "tensorrt.";
// 一个模型的编译结果 100 多 MB，留得下 30 个左右。
constexpr std::uint64_t kMaxCacheBytes = 4ull << 30;

Status invalid(std::string message) { return {StatusCode::kInvalidArgument, std::move(message)}; }

std::size_t elementSize(ElementType type) {
    switch (type) {
        case ElementType::kInt64:
            return 8;
        case ElementType::kFloat32:
        case ElementType::kInt32:
            return 4;
        default:
            return 1;
    }
}

std::size_t elementCount(const std::vector<std::int64_t>& shape) {
    std::size_t count = 1;
    for (const std::int64_t dim : shape) count *= static_cast<std::size_t>(dim);
    return count;
}

// "gpu:1" 里的 1；不带编号时为 -1，由 load 选第一块能用的。
Status parseDevice(const std::string& text, int* index) {
    *index = -1;
    if (text == "auto" || text == "gpu" || text == "cuda") return Status::Ok();
    for (const char* prefix : {"gpu:", "cuda:"}) {
        if (text.rfind(prefix, 0) != 0) continue;
        const std::string digits = text.substr(std::strlen(prefix));
        if (digits.empty() || digits.size() > 3 ||
            digits.find_first_not_of("0123456789") != std::string::npos) {
            break;
        }
        *index = std::stoi(digits);
        return Status::Ok();
    }
    return invalid(
        "unsupported device '" + text +
        "'; infer.tensorrt supports \"auto\", \"gpu\" and \"gpu:<index>\". To run on the "
        "CPU set backend to infer.openvino or infer.onnxruntime");
}

Status chooseDevice(const std::vector<tensorrt::Device>& devices, int index,
                    const tensorrt::Device** out) {
    for (const tensorrt::Device& device : devices) {
        if (index >= 0 ? device.index != index : !device.supported) continue;
        if (!device.supported) {
            return {StatusCode::kUnavailable, "GPU " + std::to_string(index) + " (" + device.name +
                                                  ") is not supported; infer.tensorrt needs a "
                                                  "GeForce GTX 16 series or newer GPU"};
        }
        *out = &device;
        return Status::Ok();
    }
    return {StatusCode::kUnavailable,
            index >= 0 ? "GPU " + std::to_string(index) + " not found (" +
                             std::to_string(devices.size()) + " NVIDIA GPU(s) present)"
                       : "no NVIDIA GPU of the GeForce GTX 16 series or newer found"};
}

Status readModel(const std::string& path_utf8, std::string* data) {
    if (path_utf8.empty()) return invalid("onnx_path is empty");
    const fs::path path = fs::u8path(path_utf8);
    std::error_code ec;
    if (!fs::exists(path, ec) || ec) {
        return {StatusCode::kNotFound, "model file not found: " + path_utf8};
    }
    if (!fs::is_regular_file(path, ec) || ec) {
        return invalid("model path is not a regular file: " + path_utf8);
    }
    const std::uintmax_t size = fs::file_size(path, ec);
    std::ifstream in(path, std::ios::binary);
    if (ec || !in) return {StatusCode::kNotFound, "cannot open model file: " + path_utf8};
    data->resize(static_cast<std::size_t>(size));
    if (!in.read(data->data(), static_cast<std::streamsize>(data->size()))) {
        return {StatusCode::kInternal, "cannot read model file: " + path_utf8};
    }
    return Status::Ok();
}

bool isOutOfMemory(const Status& st) {
    return st.message().rfind(tensorrt::kOutOfMemoryPrefix, 0) == 0;
}

// 四舍五入，超出范围的截到边上。
template <typename T>
bool toIntegers(const std::vector<float>& src, void* dst) {
    // 2^63 不能用 int64 表示，所以上限按“小于 max + 1”判断。
    const double low = static_cast<double>(std::numeric_limits<T>::min());
    const double high = std::ldexp(1.0, std::numeric_limits<T>::digits);
    char* out = static_cast<char*>(dst);
    for (std::size_t i = 0; i < src.size(); ++i) {
        if (!std::isfinite(src[i])) return false;
        const double rounded = std::round(static_cast<double>(src[i]));
        const T value = rounded <= low    ? std::numeric_limits<T>::min()
                        : rounded >= high ? std::numeric_limits<T>::max()
                                          : static_cast<T>(rounded);
        std::memcpy(out + i * sizeof(T), &value, sizeof(T));
    }
    return true;
}

template <typename T>
void toFloats(const void* src, std::vector<float>* dst) {
    const char* in = static_cast<const char*>(src);
    for (std::size_t i = 0; i < dst->size(); ++i) {
        T value;
        std::memcpy(&value, in + i * sizeof(T), sizeof(T));
        (*dst)[i] = static_cast<float>(value);
    }
}

// 按模型声明的类型写进输入缓冲区。
bool writeInput(ElementType type, const std::vector<float>& src, void* dst) {
    switch (type) {
        case ElementType::kFloat32:
            std::memcpy(dst, src.data(), src.size() * sizeof(float));
            return true;
        case ElementType::kInt64:
            return toIntegers<std::int64_t>(src, dst);
        case ElementType::kInt32:
            return toIntegers<std::int32_t>(src, dst);
        case ElementType::kInt8:
            return toIntegers<std::int8_t>(src, dst);
        case ElementType::kUInt8:
            return toIntegers<std::uint8_t>(src, dst);
        case ElementType::kBool:
            for (std::size_t i = 0; i < src.size(); ++i) {
                static_cast<unsigned char*>(dst)[i] = src[i] != 0.0f ? 1 : 0;
            }
            return true;
    }
    return false;
}

void readOutput(ElementType type, const void* src, std::vector<float>* dst) {
    switch (type) {
        case ElementType::kFloat32:
            std::memcpy(dst->data(), src, dst->size() * sizeof(float));
            return;
        case ElementType::kInt64:
            return toFloats<std::int64_t>(src, dst);
        case ElementType::kInt32:
            return toFloats<std::int32_t>(src, dst);
        case ElementType::kInt8:
            return toFloats<std::int8_t>(src, dst);
        case ElementType::kUInt8:
            return toFloats<std::uint8_t>(src, dst);
        case ElementType::kBool:
            for (std::size_t i = 0; i < dst->size(); ++i) {
                (*dst)[i] = static_cast<const unsigned char*>(src)[i] != 0 ? 1.0f : 0.0f;
            }
            return;
    }
}

// 第一次推理比后面的慢得多（要为这块显卡现编译），加载时先用全 0 的输入跑一次。
Status warmUp(IGpuModel* model) {
    for (std::size_t i = 0; i < model->inputs().size(); ++i) {
        const TensorInfo& info = model->inputs()[i];
        std::memset(model->inputBuffer(i), 0, elementCount(info.shape) * elementSize(info.type));
    }
    return model->run();
}

std::vector<TensorDesc> describe(const std::vector<TensorInfo>& infos) {
    std::vector<TensorDesc> descs;
    descs.reserve(infos.size());
    for (const TensorInfo& info : infos) descs.push_back({info.name, info.shape});
    return descs;
}

}  // namespace

void RuntimeHost::configure(const tensorrt::Settings& settings) {
    std::lock_guard<std::mutex> lock(mutex_);
    settings_ = settings;
}

tensorrt::Settings RuntimeHost::settings() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return settings_;
}

Status RuntimeHost::open(std::shared_ptr<IGpuRuntime>* runtime, std::string* reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!runtime_) {
        std::shared_ptr<IGpuRuntime> opened;
        const Status st = open_(settings_.runtime_dir, &opened, reason);
        if (!st.ok()) return st;
        runtime_ = std::move(opened);
    }
    *runtime = runtime_;
    return Status::Ok();
}

void RuntimeHost::probe(tensorrt::Probe* probe) {
    *probe = {};
    std::shared_ptr<IGpuRuntime> runtime;
    const Status st = open(&runtime, &probe->reason);
    if (!st.ok()) {
        probe->message = st.message();
        return;
    }
    probe->runtime_version = runtime->version();
    probe->driver_version = runtime->driverVersion();
    probe->devices = runtime->devices();
    const tensorrt::Device* device = nullptr;
    const Status device_st = chooseDevice(probe->devices, -1, &device);
    if (!device_st.ok()) {
        probe->reason =
            probe->devices.empty() ? tensorrt::kGpuNotAccessible : tensorrt::kNotSupported;
        probe->message = device_st.message();
    }
}

BackendInfo TensorRtBackend::info() const {
    BackendInfo info;
    info.name = "infer.tensorrt";
    info.version = "0.1.0";
    info.license = "Apache-2.0 AND LicenseRef-NVIDIA-TensorRT-RTX";
    info.summary = "TensorRT for RTX inference on NVIDIA GPUs (GeForce GTX 16 series and newer)";
    info.priority = 300;
    return info;
}

bool TensorRtBackend::available() const {
    try {
        if (!host_.settings().enabled) return false;
        std::shared_ptr<IGpuRuntime> runtime;
        std::string reason;
        if (!host_.open(&runtime, &reason).ok()) return false;
        const tensorrt::Device* device = nullptr;
        return chooseDevice(runtime->devices(), -1, &device).ok();
    } catch (...) {
        return false;
    }
}

Status TensorRtBackend::load(const ModelSpec& spec) {
    if (model_) return {StatusCode::kFailedPrecondition, "model is already loaded"};
    try {
        const Status st = loadModel(spec);
        if (!st.ok()) model_.reset();
        return st;
    } catch (const std::exception& e) {
        model_.reset();
        return {StatusCode::kInternal, std::string("infer.tensorrt load: ") + e.what()};
    } catch (...) {
        model_.reset();
        return {StatusCode::kInternal, "infer.tensorrt load: unknown exception"};
    }
}

Status TensorRtBackend::loadModel(const ModelSpec& spec) {
    if (spec.precision != "fp32") {
        return invalid("unsupported precision '" + spec.precision +
                       "'; infer.tensorrt only supports \"fp32\"");
    }
    int device_index = -1;
    Status st = parseDevice(spec.device, &device_index);
    if (!st.ok()) return st;

    const tensorrt::Settings settings = host_.settings();
    std::string cache_dir = settings.cache_dir;
    for (const auto& [key, value] : spec.options) {
        if (key.rfind(kOptionPrefix, 0) != 0) continue;
        if (key != "tensorrt.cache_dir") {
            return invalid("unknown option '" + key + "' for infer.tensorrt");
        }
        cache_dir = value;
    }
    if (!settings.enabled) {
        return {StatusCode::kUnavailable, "GPU acceleration is turned off"};
    }
    std::string reason;
    st = host_.open(&runtime_, &reason);
    if (!st.ok()) return {StatusCode::kUnavailable, st.message()};
    const tensorrt::Device* device = nullptr;
    st = chooseDevice(runtime_->devices(), device_index, &device);
    if (!st.ok()) return st;

    std::string onnx;
    st = readModel(spec.onnx_path, &onnx);
    if (!st.ok()) return st;

    // 引擎由模型、编译时用的尺寸和运行库的版本决定。RTX 30 系列以后的显卡通用，
    // GTX 16、RTX 20 系列另有一份。临时编译的显卡程序还跟显卡和驱动有关。
    const bool turing = device->architecture == tensorrt::kTuring;
    const EngineCache cache(cache_dir);
    std::string shapes_key;
    for (const auto& shape : spec.static_shapes) {
        shapes_key += shapes_key.empty() ? "shapes=" : ",";
        for (const std::int64_t dim : shape) shapes_key += "x" + std::to_string(dim);
    }
    if (!shapes_key.empty()) shapes_key += ";";
    const std::string engine_key = std::string("engine;v1;") + (turing ? "turing;" : "") +
                                   shapes_key + "runtime=" + runtime_->version() +
                                   ";model=" + fingerprint(onnx);
    const std::string kernels_key = "kernels;" + engine_key + ";gpu=" + device->name +
                                    ";arch=" + std::to_string(device->architecture) +
                                    ";driver=" + runtime_->driverVersion();

    std::unique_lock<std::mutex> build_lock(host_.buildMutex());
    std::string engine, kernels;
    const bool cached = cache.read(engine_key, &engine);
    cache.read(kernels_key, &kernels);
    // 存着的用不了时（比如 NVIDIA 改了格式），扔掉重新编译一次。
    for (bool from_cache : {cached || !kernels.empty(), false}) {
        if (engine.empty()) {
            st = runtime_->compile(onnx, spec.static_shapes, turing, &engine);
            if (!st.ok())
                return {st.code(), "cannot compile '" + spec.onnx_path + "': " + st.message()};
            cache.write(engine_key, engine);
        }
        st = runtime_->load(engine, kernels, device->index, &model_);
        if (st.ok()) st = warmUp(model_.get());
        if (st.ok() || !from_cache || isOutOfMemory(st)) break;
        model_.reset();
        engine.clear();
        kernels.clear();
        cache.remove(engine_key);
        cache.remove(kernels_key);
    }
    if (!st.ok()) return st;

    std::string new_kernels;
    if (model_->takeKernels(&new_kernels).ok() && !new_kernels.empty()) {
        cache.write(kernels_key, new_kernels);
    }
    cache.prune(kMaxCacheBytes);
    build_lock.unlock();

    input_descs_ = describe(model_->inputs());
    output_descs_ = describe(model_->outputs());
    return Status::Ok();
}

Status TensorRtBackend::infer(const std::vector<Tensor>& inputs, std::vector<Tensor>* outputs) {
    if (!model_) return {StatusCode::kFailedPrecondition, "model is not loaded"};
    if (outputs == nullptr) return invalid("outputs pointer is null");
    try {
        const std::vector<TensorInfo>& in_infos = model_->inputs();
        if (inputs.size() != in_infos.size()) {
            return invalid("expected " + std::to_string(in_infos.size()) + " input(s), got " +
                           std::to_string(inputs.size()));
        }
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            const Tensor& in = inputs[i];
            const TensorInfo& info = in_infos[i];
            if (!in.name.empty() && in.name != info.name) {
                return invalid("input #" + std::to_string(i) + " name mismatch: expected '" +
                               info.name + "', got '" + in.name + "'");
            }
            if (in.shape != info.shape) {
                std::string expected, actual;
                for (const std::int64_t dim : info.shape) expected += " " + std::to_string(dim);
                for (const std::int64_t dim : in.shape) actual += " " + std::to_string(dim);
                return invalid("input '" + info.name + "' shape mismatch: expected [" + expected +
                               " ], got [" + actual + " ]");
            }
            if (in.data.size() != elementCount(info.shape)) {
                return invalid("input '" + info.name + "' data size mismatch: expected " +
                               std::to_string(elementCount(info.shape)) + " element(s), got " +
                               std::to_string(in.data.size()));
            }
            if (!writeInput(info.type, in.data, model_->inputBuffer(i))) {
                return invalid("input '" + info.name +
                               "' contains non-finite value for integer tensor");
            }
        }
        const Status st = model_->run();
        if (!st.ok()) return st;

        const std::vector<TensorInfo>& out_infos = model_->outputs();
        outputs->resize(out_infos.size());
        for (std::size_t i = 0; i < out_infos.size(); ++i) {
            Tensor& out = (*outputs)[i];
            out.name = out_infos[i].name;
            out.shape = out_infos[i].shape;
            out.data.resize(elementCount(out_infos[i].shape));
            readOutput(out_infos[i].type, model_->outputBuffer(i), &out.data);
        }
        return Status::Ok();
    } catch (const std::exception& e) {
        return {StatusCode::kInternal, std::string("infer.tensorrt infer: ") + e.what()};
    } catch (...) {
        return {StatusCode::kInternal, "infer.tensorrt infer: unknown exception"};
    }
}

}  // namespace infer_tensorrt
}  // namespace oi
