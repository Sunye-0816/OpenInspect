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
constexpr std::int32_t kMaxTopK = 3840;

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
// 这类内联函数要链接运行库，所以自己按名字找；类型直接取头文件里的声明，不自己写。
struct Library {
    std::shared_ptr<CudaDriver> driver;
    decltype(&::createInferBuilder_INTERNAL) create_builder = nullptr;
    decltype(&::createInferRuntime_INTERNAL) create_runtime = nullptr;
    decltype(&::createNvOnnxParser_INTERNAL) create_parser = nullptr;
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

// output 是不是只拿去切：模型的输出、别的算子都没用到它。
bool onlySliced(const nv::INetworkDefinition& network, const nv::ITensor* output) {
    if (output->isNetworkOutput()) return false;
    for (std::int32_t i = 0; i < network.getNbLayers(); ++i) {
        const nv::ILayer* layer = network.getLayer(i);
        for (std::int32_t j = 0; j < layer->getNbInputs(); ++j) {
            if (layer->getInput(j) != output) continue;
            // 补边（Pad）也是用切片做的，越界时填数，不会报错，不能算。
            if (j != 0 || layer->getType() != nv::LayerType::kSLICE ||
                static_cast<const nv::ISliceLayer*>(layer)->getMode() !=
                    nv::SampleMode::kSTRICT_BOUNDS) {
                return false;
            }
        }
    }
    return true;
}

// Dinomaly 给整张热力图排序，再切出最大的那一小段求平均，排序的个数超过了 TopK 的上限。只选最大的
// 3840 个，切出来的一样；要切的超出这 3840 个时，编译会报越界。
void shrinkTopK(const nv::INetworkDefinition& network) {
    for (std::int32_t i = 0; i < network.getNbLayers(); ++i) {
        if (network.getLayer(i)->getType() != nv::LayerType::kTOPK) continue;
        auto* top_k = static_cast<nv::ITopKLayer*>(network.getLayer(i));
        // 模型里的 K 是一个输入，getK() 是 -1，所以看输出的形状。
        const nv::Dims shape = top_k->getOutput(0)->getDimensions();
        bool too_many = false;
        for (std::int32_t axis = 0; axis < shape.nbDims; ++axis) {
            if ((top_k->getReduceAxes() >> axis & 1u) != 0) too_many = shape.d[axis] > kMaxTopK;
        }
        if (too_many && onlySliced(network, top_k->getOutput(0)) &&
            onlySliced(network, top_k->getOutput(1))) {
            top_k->setK(kMaxTopK);
        }
    }
}

// 用 output 的地方全都改成用 replacement：别的算子的输入，和模型的输出（名字、顺序不变）。
void replaceUses(nv::INetworkDefinition* network, nv::ITensor* output, nv::ITensor* replacement,
                 const std::vector<nv::ILayer*>& layers) {
    for (nv::ILayer* layer : layers) {
        for (std::int32_t i = 0; i < layer->getNbInputs(); ++i) {
            if (layer->getInput(i) == output) layer->setInput(i, *replacement);
        }
    }
    if (!output->isNetworkOutput()) return;
    const std::string name = output->getName();
    output->setName((name + " (16 bit)").c_str());
    replacement->setName(name.c_str());
    std::vector<nv::ITensor*> outputs;
    for (std::int32_t i = 0; i < network->getNbOutputs(); ++i) {
        outputs.push_back(network->getOutput(i));
    }
    for (nv::ITensor* tensor : outputs) network->unmarkOutput(*tensor);
    for (nv::ITensor* tensor : outputs) {
        network->markOutput(tensor == output ? *replacement : *tensor);
    }
}

// GTX 16、RTX 20 系列上没有 32 位浮点的矩阵乘法：输入转成 16 位，算完再转回来。
void multiplyIn16Bits(nv::INetworkDefinition* network) {
    std::vector<nv::ILayer*> layers;  // 原来的那些，不包括下面加的转换
    for (std::int32_t i = 0; i < network->getNbLayers(); ++i) {
        layers.push_back(network->getLayer(i));
    }
    for (nv::ILayer* layer : layers) {
        if (layer->getType() != nv::LayerType::kMATRIX_MULTIPLY ||
            layer->getInput(0)->getType() != nv::DataType::kFLOAT) {
            continue;
        }
        for (std::int32_t i = 0; i < layer->getNbInputs(); ++i) {
            layer->setInput(
                i, *network->addCast(*layer->getInput(i), nv::DataType::kHALF)->getOutput(0));
        }
        nv::ITensor* output = layer->getOutput(0);
        replaceUses(network, output, network->addCast(*output, nv::DataType::kFLOAT)->getOutput(0),
                    layers);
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

    Status compile(const std::string& onnx, const std::vector<std::vector<std::int64_t>>& shapes,
                   bool turing, std::string* engine) override {
        ErrorLog log;
        const std::unique_ptr<nv::IBuilder> builder(
            static_cast<nv::IBuilder*>(library_.create_builder(&log, NV_TENSORRT_VERSION)));
        if (!builder) return log.failure(StatusCode::kInternal, "cannot create the builder");
        // 不用指定强类型（按模型里写的精度算），这一版总是这样。
        const std::unique_ptr<nv::INetworkDefinition> network(builder->createNetworkV2(0));
        if (!network) return log.failure(StatusCode::kInternal, "cannot create the network");
        const std::unique_ptr<nvonnxparser::IParser> parser(static_cast<nvonnxparser::IParser*>(
            library_.create_parser(network.get(), &log, NV_ONNX_PARSER_VERSION)));
        if (!parser) return log.failure(StatusCode::kInternal, "cannot create the ONNX parser");
        if (!parser->parse(onnx.data(), onnx.size())) {
            return log.failure(StatusCode::kInvalidArgument, "the model is not supported");
        }
        for (std::int32_t i = 0; i < network->getNbInputs(); ++i) {
            nv::ITensor* input = network->getInput(i);
            nv::Dims shape = input->getDimensions();
            const auto index = static_cast<std::size_t>(i);
            const auto rank = static_cast<std::size_t>(std::max(shape.nbDims, 0));
            const bool given = index < shapes.size() && shapes[index].size() == rank;
            bool dynamic = false;
            for (std::size_t d = 0; d < rank; ++d) {
                if (shape.d[d] != -1) continue;
                dynamic = true;
                if (given) {
                    shape.d[d] = shapes[index][d];
                } else if (d == 0) {
                    shape.d[d] = 1;
                }
            }
            if (std::any_of(shape.d, shape.d + rank, [](std::int64_t dim) { return dim <= 0; })) {
                return {StatusCode::kInvalidArgument, "input '" + std::string(input->getName()) +
                                                          "' has dynamic dimensions other than "
                                                          "the batch size and no fixed shape was "
                                                          "given"};
            }
            if (dynamic) input->setDimensions(shape);
        }
        shrinkTopK(*network);
        if (turing) multiplyIn16Bits(network.get());
        const std::unique_ptr<nv::IBuilderConfig> config(builder->createBuilderConfig());
        if (!config) return log.failure(StatusCode::kInternal, "cannot create the builder config");
        // TensorRT 默认允许乘法前把数舍入到 10 位尾数（TF32），结果会和 CPU 差得更多。
        config->clearFlag(nv::BuilderFlag::kTF32);
        // 不指定时是给 RTX 30 系列以后的全部显卡编译，不包括 GTX 16、RTX 20 系列。
        if (turing && (!config->setNbComputeCapabilities(1) ||
                       !config->setComputeCapability(nv::ComputeCapability::kSM75, 0))) {
            return log.failure(StatusCode::kInternal, "cannot compile for this GPU");
        }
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
    library.create_builder = reinterpret_cast<decltype(library.create_builder)>(
        findSymbol(core, "createInferBuilder_INTERNAL"));
    library.create_runtime = reinterpret_cast<decltype(library.create_runtime)>(
        findSymbol(core, "createInferRuntime_INTERNAL"));
    library.create_parser = reinterpret_cast<decltype(library.create_parser)>(
        findSymbol(parser, "createNvOnnxParser_INTERNAL"));
    const auto version =
        reinterpret_cast<decltype(&::getInferLibVersion)>(findSymbol(core, "getInferLibVersion"));
    if (library.create_builder == nullptr || library.create_runtime == nullptr ||
        library.create_parser == nullptr || version == nullptr) {
        return {StatusCode::kUnavailable, "the TensorRT libraries do not match"};
    }
    library.version = std::to_string(NV_TENSORRT_MAJOR) + "." + std::to_string(NV_TENSORRT_MINOR) +
                      "." + std::to_string(NV_TENSORRT_PATCH) + "." +
                      std::to_string(NV_TENSORRT_BUILD);
    if (version() != NV_TENSORRT_VERSION) {  // 1.8.2 是 10802
        return {StatusCode::kUnavailable, "TensorRT " + std::to_string(version()) + " found, " +
                                              std::to_string(NV_TENSORRT_VERSION) + " (" +
                                              library.version + ") is needed"};
    }
    reason->clear();
    *runtime = std::make_shared<TrtRuntime>(std::move(library));
    return Status::Ok();
}

}  // namespace infer_tensorrt
}  // namespace oi
