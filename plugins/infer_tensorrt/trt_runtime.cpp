// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "trt_runtime.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <utility>
#include <vector>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4100 4996)  // 头文件里没用到的参数、标成过时的接口
#endif
#include <NvInfer.h>
#include <NvInferRuntime.h>
#include <NvOnnxParser.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include "cuda_driver.h"
#include "oi/platform.h"

namespace fs = std::filesystem;
namespace nv = nvinfer1;

namespace oi {
namespace infer_tensorrt {
namespace {

#if defined(_WIN32)
constexpr char kRuntimeLibrary[] = "tensorrt_rtx_1_8.dll";
constexpr char kParserLibrary[] = "tensorrt_onnxparser_rtx_1_8.dll";
#else
constexpr char kRuntimeLibrary[] = "libtensorrt_rtx.so.1";
constexpr char kParserLibrary[] = "libtensorrt_onnxparser_rtx.so.1";
#endif

// TopK 一次最多选这么多，见 TensorRT 的算子说明。
constexpr std::int64_t kMaxTopK = 3840;

// TensorRT 出错时只返回空指针或 false，原因写在日志里。记下最早的几条错误，拼进 Status。
class ErrorLog : public nv::ILogger {
public:
    void log(Severity severity, const char* message) noexcept override {
        if (severity != Severity::kERROR && severity != Severity::kINTERNAL_ERROR) return;
        try {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (text_.size() < 2000) text_ += (text_.empty() ? "" : "; ") + std::string(message);
        } catch (...) {
        }
    }
    void clear() {
        const std::lock_guard<std::mutex> lock(mutex_);
        text_.clear();
    }
    Status failure(StatusCode code, const std::string& what) {
        const std::lock_guard<std::mutex> lock(mutex_);
        const std::string message = what + ": " + (text_.empty() ? "no details" : text_);
        // 找不到专门的错误码，只能看消息。
        const bool out_of_memory = text_.find("OutOfMemory") != std::string::npos ||
                                   text_.find("out of memory") != std::string::npos;
        return {out_of_memory ? StatusCode::kUnavailable : code,
                out_of_memory ? tensorrt::kOutOfMemoryPrefix + (": " + message) : message};
    }

private:
    std::mutex mutex_;
    std::string text_;
};

// 运行库导出的几个入口。NvInfer.h 里 createInferBuilder
// 这类内联函数要链接运行库，所以自己按名字找。
struct Library {
    using CreateFn = void* (*)(void* logger, int version);
    using CreateParserFn = void* (*)(void* network, void* logger, int version);
    using VersionFn = const char* (*)();

    std::shared_ptr<CudaDriver> driver;
    CreateFn create_builder = nullptr, create_runtime = nullptr;
    CreateParserFn create_parser = nullptr;
    std::string version;
};

bool toElementType(nv::DataType type, ElementType* out) {
    switch (type) {
        case nv::DataType::kFLOAT:
            *out = ElementType::kFloat32;
            return true;
        case nv::DataType::kINT64:
            *out = ElementType::kInt64;
            return true;
        case nv::DataType::kINT32:
            *out = ElementType::kInt32;
            return true;
        case nv::DataType::kINT8:
            *out = ElementType::kInt8;
            return true;
        case nv::DataType::kUINT8:
            *out = ElementType::kUInt8;
            return true;
        case nv::DataType::kBOOL:
            *out = ElementType::kBool;
            return true;
        default:
            return false;
    }
}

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

// 用 output 的那些层。
std::vector<nv::ILayer*> consumers(const nv::INetworkDefinition& network,
                                   const nv::ITensor* output) {
    std::vector<nv::ILayer*> layers;
    for (std::int32_t i = 0; i < network.getNbLayers(); ++i) {
        nv::ILayer* layer = network.getLayer(i);
        for (std::int32_t j = 0; j < layer->getNbInputs(); ++j) {
            if (layer->getInput(j) != output) continue;
            layers.push_back(layer);
            break;
        }
    }
    return layers;
}

// Dinomaly 给整张热力图排序，再切出最大的那一小段求平均，排序的个数超过了 TopK 的上限。只选切得到的
// 那些，结果一样。切的不是从头开始的固定一段时不动，让编译报错。
void shrinkTopK(const nv::INetworkDefinition& network) {
    for (std::int32_t i = 0; i < network.getNbLayers(); ++i) {
        if (network.getLayer(i)->getType() != nv::LayerType::kTOPK) continue;
        auto* top_k = static_cast<nv::ITopKLayer*>(network.getLayer(i));
        if (top_k->getK() <= kMaxTopK) continue;
        std::int64_t needed = 0;
        bool only_slices = true;
        for (std::int32_t j = 0; j < top_k->getNbOutputs(); ++j) {
            const nv::ITensor* output = top_k->getOutput(j);
            only_slices = only_slices && !output->isNetworkOutput();
            const int axis = output->getDimensions().nbDims - 1;
            for (nv::ILayer* layer : consumers(network, output)) {
                if (layer->getType() != nv::LayerType::kSLICE || layer->getNbInputs() != 1) {
                    only_slices = false;
                    break;
                }
                const auto* slice = static_cast<nv::ISliceLayer*>(layer);
                if (slice->getStride().d[axis] != 1) only_slices = false;
                needed = std::max<std::int64_t>(
                    needed, slice->getStart().d[axis] + slice->getSize().d[axis]);
            }
        }
        if (only_slices && needed > 0 && needed <= kMaxTopK) {
            top_k->setK(static_cast<std::int32_t>(needed));
        }
    }
}

class TrtModel : public IGpuModel {
public:
    // 失败时可以直接析构。
    Status load(const Library& library, const std::string& engine, const std::string& kernels,
                int device) {
        Status st = CudaSession::create(library.driver, device, &session_);
        if (!st.ok()) return st;
        const CudaSession::Current current(*session_);
        if (!current.status().ok()) return current.status();
        log_.clear();
        runtime_.reset(
            static_cast<nv::IRuntime*>(library.create_runtime(&log_, NV_TENSORRT_VERSION)));
        if (!runtime_) return log_.failure(StatusCode::kInternal, "cannot create the runtime");
        engine_.reset(runtime_->deserializeCudaEngine(engine.data(), engine.size()));
        if (!engine_) return log_.failure(StatusCode::kInternal, "cannot load the compiled model");

        config_.reset(engine_->createRuntimeConfig());
        if (config_) kernel_cache_.reset(config_->createRuntimeCache());
        if (!kernel_cache_) {
            return log_.failure(StatusCode::kInternal, "cannot create the runtime cache");
        }
        if (!kernels.empty() && !kernel_cache_->deserialize(kernels.data(), kernels.size())) {
            return log_.failure(StatusCode::kInternal, "cannot load the stored GPU programs");
        }
        if (!config_->setRuntimeCache(*kernel_cache_)) {
            return log_.failure(StatusCode::kInternal, "cannot use the runtime cache");
        }
        had_kernels_ = !kernels.empty();
        context_.reset(engine_->createExecutionContext(config_.get()));
        if (!context_) {
            return log_.failure(StatusCode::kInternal, "cannot create the execution context");
        }
        // 输入在前，输出在后，两组各自的顺序同模型文件。
        for (const nv::TensorIOMode mode : {nv::TensorIOMode::kINPUT, nv::TensorIOMode::kOUTPUT}) {
            for (std::int32_t i = 0; i < engine_->getNbIOTensors(); ++i) {
                const char* name = engine_->getIOTensorName(i);
                if (engine_->getTensorIOMode(name) != mode) continue;
                st = addTensor(name, mode == nv::TensorIOMode::kINPUT ? &inputs_ : &outputs_);
                if (!st.ok()) return st;
            }
        }
        return Status::Ok();
    }

    ~TrtModel() override {
        if (!session_) return;
        // 下面这些要在显卡的上下文里释放，然后才是 session_。
        const CudaSession::Current current(*session_);
        context_.reset();
        kernel_cache_.reset();
        config_.reset();
        engine_.reset();
        runtime_.reset();
    }

    const std::vector<TensorInfo>& inputs() const override { return inputs_; }
    const std::vector<TensorInfo>& outputs() const override { return outputs_; }
    void* inputBuffer(std::size_t index) override { return session_->host(index); }
    const void* outputBuffer(std::size_t index) const override {
        return session_->host(inputs_.size() + index);
    }

    Status run() override {
        const CudaSession::Current current(*session_);
        if (!current.status().ok()) return current.status();
        for (std::size_t i = 0; i < inputs_.size(); ++i) {
            const Status st = session_->upload(i);
            if (!st.ok()) return st;
        }
        log_.clear();
        if (!context_->enqueueV3(static_cast<cudaStream_t>(session_->stream()))) {
            return log_.failure(StatusCode::kInternal, "inference failed on the GPU");
        }
        for (std::size_t i = 0; i < outputs_.size(); ++i) {
            const Status st = session_->download(inputs_.size() + i);
            if (!st.ok()) return st;
        }
        return session_->synchronize();
    }

    Status takeKernels(std::string* kernels) override {
        kernels->clear();
        if (had_kernels_) return Status::Ok();
        const CudaSession::Current current(*session_);
        if (!current.status().ok()) return current.status();
        const std::unique_ptr<nv::IHostMemory> data(kernel_cache_->serialize());
        if (!data) return log_.failure(StatusCode::kInternal, "cannot store the GPU programs");
        kernels->assign(static_cast<const char*>(data->data()), data->size());
        had_kernels_ = true;
        return Status::Ok();
    }

private:
    Status addTensor(const char* name, std::vector<TensorInfo>* tensors) {
        TensorInfo info;
        info.name = name;
        if (!toElementType(engine_->getTensorDataType(name), &info.type)) {
            return {StatusCode::kInvalidArgument,
                    "tensor '" + info.name + "' has a type that is not supported"};
        }
        const nv::Dims shape = context_->getTensorShape(name);
        std::size_t bytes = elementSize(info.type);
        for (std::int32_t i = 0; i < shape.nbDims; ++i) {
            if (shape.d[i] <= 0) {
                return {StatusCode::kInvalidArgument,
                        "tensor '" + info.name + "' has no fixed shape"};
            }
            info.shape.push_back(shape.d[i]);
            bytes *= static_cast<std::size_t>(shape.d[i]);
        }
        const std::size_t index = inputs_.size() + outputs_.size();
        const Status st = session_->addBuffer(bytes);
        if (!st.ok()) return st;
        if (!context_->setTensorAddress(name, session_->device(index))) {
            return log_.failure(StatusCode::kInternal, "cannot bind tensor '" + info.name + "'");
        }
        tensors->push_back(std::move(info));
        return Status::Ok();
    }

    ErrorLog log_;  // 下面的都会用到它，最后析构
    std::unique_ptr<CudaSession> session_;
    std::unique_ptr<nv::IRuntime> runtime_;
    std::unique_ptr<nv::ICudaEngine> engine_;
    std::unique_ptr<nv::IRuntimeConfig> config_;
    std::unique_ptr<nv::IRuntimeCache> kernel_cache_;
    std::unique_ptr<nv::IExecutionContext> context_;
    std::vector<TensorInfo> inputs_, outputs_;
    bool had_kernels_ = false;
};

class TrtRuntime : public IGpuRuntime {
public:
    explicit TrtRuntime(Library library) : library_(std::move(library)) {}

    std::string version() const override { return library_.version; }
    std::string driverVersion() const override { return library_.driver->version(); }
    const std::vector<tensorrt::Device>& devices() const override {
        return library_.driver->devices();
    }

    // 不指定显卡，默认就是给 RTX 30 系列以后的全部显卡编译。
    Status compile(const std::string& onnx, std::string* engine) override {
        ErrorLog log;
        const std::unique_ptr<nv::IBuilder> builder(
            static_cast<nv::IBuilder*>(library_.create_builder(&log, NV_TENSORRT_VERSION)));
        if (!builder) return log.failure(StatusCode::kInternal, "cannot create the builder");
        // 不用指定强类型（按模型里写的精度算），这一版总是这样。
        const std::unique_ptr<nv::INetworkDefinition> network(builder->createNetworkV2(0));
        if (!network) return log.failure(StatusCode::kInternal, "cannot create the network");
        const std::unique_ptr<nvonnxparser::IParser> parser(static_cast<nvonnxparser::IParser*>(
            library_.create_parser(network.get(), &log, NV_TENSORRT_VERSION)));
        if (!parser) return log.failure(StatusCode::kInternal, "cannot create the ONNX parser");
        if (!parser->parse(onnx.data(), onnx.size())) {
            return log.failure(StatusCode::kInvalidArgument, "the model is not supported");
        }
        for (std::int32_t i = 0; i < network->getNbInputs(); ++i) {
            nv::ITensor* input = network->getInput(i);
            nv::Dims shape = input->getDimensions();
            if (shape.nbDims > 0 && shape.d[0] == -1) {
                shape.d[0] = 1;
                input->setDimensions(shape);
            }
            if (std::any_of(shape.d, shape.d + shape.nbDims,
                            [](std::int64_t dim) { return dim <= 0; })) {
                return {StatusCode::kInvalidArgument, "input '" + std::string(input->getName()) +
                                                          "' has dynamic dimensions other than "
                                                          "the batch size"};
            }
        }
        shrinkTopK(*network);
        const std::unique_ptr<nv::IBuilderConfig> config(builder->createBuilderConfig());
        if (!config) return log.failure(StatusCode::kInternal, "cannot create the builder config");
        // TensorRT 默认允许乘法前把数舍入到 10 位尾数（TF32），结果会和 CPU 差得更多。
        config->clearFlag(nv::BuilderFlag::kTF32);
        const std::unique_ptr<nv::IHostMemory> built(
            builder->buildSerializedNetwork(*network, *config));
        if (!built) return log.failure(StatusCode::kInvalidArgument, "the model is not supported");
        engine->assign(static_cast<const char*>(built->data()), built->size());
        return Status::Ok();
    }

    Status load(const std::string& engine, const std::string& kernels, int device,
                std::unique_ptr<IGpuModel>* model) override {
        auto loaded = std::make_unique<TrtModel>();
        const Status st = loaded->load(library_, engine, kernels, device);
        if (st.ok()) *model = std::move(loaded);
        return st;
    }

private:
    const Library library_;
};

}  // namespace

Status openTrtRuntime(const std::string& dir, const std::vector<std::string>& drivers,
                      std::shared_ptr<IGpuRuntime>* runtime, std::string* reason) {
    const fs::path root = fs::u8path(dir);
    std::error_code ec;
    for (const char* name : {kRuntimeLibrary, kParserLibrary}) {
        if (dir.empty() || !fs::is_regular_file(root / name, ec)) {
            *reason = tensorrt::kRuntimeMissing;
            return {StatusCode::kUnavailable, std::string("no ") + name + " in '" + dir + "'"};
        }
    }
    // 先看驱动：没有驱动时不用加载 200 MB 的运行库。
    Library library;
    Status st = CudaDriver::open(drivers, &library.driver, reason);
    if (!st.ok()) return st;

    // ONNX 解析库要用运行库，先加载运行库。
    *reason = tensorrt::kRuntimeBroken;
    void* core = nullptr;
    void* parser = nullptr;
    st = loadLibrary((root / kRuntimeLibrary).u8string(), &core);
    if (st.ok()) st = loadLibrary((root / kParserLibrary).u8string(), &parser);
    if (!st.ok()) return {StatusCode::kUnavailable, "cannot load TensorRT: " + st.message()};
    library.create_builder =
        reinterpret_cast<Library::CreateFn>(findSymbol(core, "createInferBuilder_INTERNAL"));
    library.create_runtime =
        reinterpret_cast<Library::CreateFn>(findSymbol(core, "createInferRuntime_INTERNAL"));
    library.create_parser = reinterpret_cast<Library::CreateParserFn>(
        findSymbol(parser, "createNvOnnxParser_INTERNAL"));
    const auto version =
        reinterpret_cast<Library::VersionFn>(findSymbol(core, "getInferLibVersion"));
    if (library.create_builder == nullptr || library.create_runtime == nullptr ||
        library.create_parser == nullptr || version == nullptr) {
        return {StatusCode::kUnavailable, "the TensorRT libraries do not match"};
    }
    const std::string found = version();
    const std::string wanted = std::to_string(NV_TENSORRT_MAJOR) + "." +
                               std::to_string(NV_TENSORRT_MINOR) + "." +
                               std::to_string(NV_TENSORRT_PATCH);
    library.version = wanted + "." + std::to_string(NV_TENSORRT_BUILD);
    // 不管运行库报的版本带不带最后的编译号都认。
    if (found != wanted && found != library.version) {
        return {StatusCode::kUnavailable,
                "TensorRT " + found + " found, " + library.version + " is needed"};
    }
    reason->clear();
    *runtime = std::make_shared<TrtRuntime>(std::move(library));
    return Status::Ok();
}

}  // namespace infer_tensorrt
}  // namespace oi
