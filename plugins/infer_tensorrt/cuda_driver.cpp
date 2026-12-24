// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "cuda_driver.h"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <system_error>
#include <type_traits>
#include <utility>

#include "oi/platform.h"

namespace fs = std::filesystem;

namespace oi {
namespace infer_tensorrt {
namespace {

// CUDA 的常量，值写在它的文档里。
constexpr int kSuccess = 0;
constexpr int kErrorOutOfMemory = 2;
constexpr int kErrorNoDevice = 100;
constexpr int kAttributeComputeCapabilityMajor = 75;
constexpr int kAttributeComputeCapabilityMinor = 76;

constexpr int kFirstSupportedArchitecture = 75;  // GTX 16、RTX 20 系列

}  // namespace

// 名字后面的 _v2 是现在的版本，CUDA 的头文件用宏把不带 _v2 的名字换成它。
struct CudaApi {
    using Context = void*;
    using Stream = void*;
    using DevicePtr = unsigned long long;

    int (*init)(unsigned flags) = nullptr;
    int (*driverGetVersion)(int* version) = nullptr;
    int (*getErrorName)(int error, const char** name) = nullptr;
    int (*getErrorString)(int error, const char** text) = nullptr;
    int (*deviceGetCount)(int* count) = nullptr;
    int (*deviceGet)(int* device, int ordinal) = nullptr;
    int (*deviceGetName)(char* name, int size, int device) = nullptr;
    int (*deviceGetAttribute)(int* value, int attribute, int device) = nullptr;
    int (*devicePrimaryCtxRetain)(Context* context, int device) = nullptr;
    int (*devicePrimaryCtxRelease)(int device) = nullptr;
    int (*ctxPushCurrent)(Context context) = nullptr;
    int (*ctxPopCurrent)(Context* context) = nullptr;
    int (*streamCreate)(Stream* stream, unsigned flags) = nullptr;
    int (*streamDestroy)(Stream stream) = nullptr;
    int (*streamSynchronize)(Stream stream) = nullptr;
    int (*memAlloc)(DevicePtr* ptr, std::size_t bytes) = nullptr;
    int (*memFree)(DevicePtr ptr) = nullptr;
    int (*memAllocHost)(void** ptr, std::size_t bytes) = nullptr;
    int (*memFreeHost)(void* ptr) = nullptr;
    int (*memcpyHtoDAsync)(DevicePtr dst, const void* src, std::size_t bytes,
                           Stream stream) = nullptr;
    int (*memcpyDtoHAsync)(void* dst, DevicePtr src, std::size_t bytes, Stream stream) = nullptr;

    // 返回缺的第一个函数的名字，都有时为空。
    std::string load(void* library) {
        std::string missing;
        const auto find = [&](auto& function, const char* name) {
            function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(
                findSymbol(library, name));
            if (function == nullptr && missing.empty()) missing = name;
        };
        find(init, "cuInit");
        find(driverGetVersion, "cuDriverGetVersion");
        find(getErrorName, "cuGetErrorName");
        find(getErrorString, "cuGetErrorString");
        find(deviceGetCount, "cuDeviceGetCount");
        find(deviceGet, "cuDeviceGet");
        find(deviceGetName, "cuDeviceGetName");
        find(deviceGetAttribute, "cuDeviceGetAttribute");
        find(devicePrimaryCtxRetain, "cuDevicePrimaryCtxRetain");
        find(devicePrimaryCtxRelease, "cuDevicePrimaryCtxRelease_v2");
        find(ctxPushCurrent, "cuCtxPushCurrent_v2");
        find(ctxPopCurrent, "cuCtxPopCurrent_v2");
        find(streamCreate, "cuStreamCreate");
        find(streamDestroy, "cuStreamDestroy_v2");
        find(streamSynchronize, "cuStreamSynchronize");
        find(memAlloc, "cuMemAlloc_v2");
        find(memFree, "cuMemFree_v2");
        find(memAllocHost, "cuMemAllocHost_v2");
        find(memFreeHost, "cuMemFreeHost");
        find(memcpyHtoDAsync, "cuMemcpyHtoDAsync_v2");
        find(memcpyDtoHAsync, "cuMemcpyDtoHAsync_v2");
        return missing;
    }
};

CudaDriver::CudaDriver() : api_(std::make_unique<CudaApi>()) {}
CudaDriver::~CudaDriver() = default;

std::vector<std::string> CudaDriver::systemLibraries() {
#if defined(_WIN32)
    const char* root = std::getenv("SystemRoot");
    return {std::string(root != nullptr ? root : "C:\\Windows") + "\\System32\\nvcuda.dll"};
#else
    return {"/usr/lib/x86_64-linux-gnu/libcuda.so.1", "/usr/lib64/libcuda.so.1",
            "/usr/lib/libcuda.so.1", "/usr/lib/wsl/lib/libcuda.so.1"};
#endif
}

Status CudaDriver::check(int result, const char* what) const {
    if (result == kSuccess) return Status::Ok();
    const char* name = nullptr;
    const char* text = nullptr;
    if (api_->getErrorName(result, &name) != kSuccess || name == nullptr) name = "unknown error";
    if (api_->getErrorString(result, &text) != kSuccess || text == nullptr) text = "";
    const std::string message = std::string(what) + " failed: " + name + " (" +
                                std::to_string(result) + ")" + (*text != '\0' ? ": " : "") + text;
    return {StatusCode::kUnavailable, result == kErrorOutOfMemory
                                          ? tensorrt::kOutOfMemoryPrefix + (": " + message)
                                          : message};
}

Status CudaDriver::open(const std::vector<std::string>& libraries,
                        std::shared_ptr<CudaDriver>* driver, std::string* reason) {
    *reason = tensorrt::kGpuNotAccessible;
    std::string path;
    for (const std::string& candidate : libraries) {
        std::error_code ec;
        if (fs::is_regular_file(fs::u8path(candidate), ec)) {
            path = candidate;
            break;
        }
    }
    if (path.empty()) return {StatusCode::kUnavailable, "the NVIDIA driver is not installed"};
    void* library = nullptr;
    const Status loaded = loadLibrary(path, &library);
    if (!loaded.ok()) {
        return {StatusCode::kUnavailable, "cannot load the NVIDIA driver: " + loaded.message()};
    }
    std::shared_ptr<CudaDriver> opened(new CudaDriver);
    CudaApi& api = *opened->api_;
    const std::string missing = api.load(library);
    if (!missing.empty()) {
        *reason = tensorrt::kDriverTooOld;
        return {StatusCode::kUnavailable, "the NVIDIA driver is too old: no " + missing};
    }

    // 没有显卡时 cuInit 返回 kErrorNoDevice；服务的账号用不了显卡时也可能是这样。
    Status st = opened->check(api.init(0), "cuInit");
    if (!st.ok()) return st;
    int version = 0;
    st = opened->check(api.driverGetVersion(&version), "cuDriverGetVersion");
    if (!st.ok()) return st;
    opened->version_ = std::to_string(version / 1000) + "." + std::to_string(version % 1000 / 10);
    if (version < kMinCudaVersion) {
        *reason = tensorrt::kDriverTooOld;
        return {StatusCode::kUnavailable, "the NVIDIA driver supports CUDA " + opened->version_ +
                                              ", 12.9 or newer is needed; update the driver"};
    }

    int count = 0;
    const int count_result = api.deviceGetCount(&count);
    if (count_result != kErrorNoDevice) st = opened->check(count_result, "cuDeviceGetCount");
    for (int i = 0; st.ok() && i < count; ++i) {
        int handle = 0, major = 0, minor = 0;
        char name[256] = {};
        st = opened->check(api.deviceGet(&handle, i), "cuDeviceGet");
        if (st.ok()) {
            st = opened->check(api.deviceGetName(name, static_cast<int>(sizeof(name)) - 1, handle),
                               "cuDeviceGetName");
        }
        if (st.ok()) {
            st = opened->check(
                api.deviceGetAttribute(&major, kAttributeComputeCapabilityMajor, handle),
                "cuDeviceGetAttribute");
        }
        if (st.ok()) {
            st = opened->check(
                api.deviceGetAttribute(&minor, kAttributeComputeCapabilityMinor, handle),
                "cuDeviceGetAttribute");
        }
        const int architecture = major * 10 + minor;
        opened->devices_.push_back(
            {i, name, architecture, architecture >= kFirstSupportedArchitecture});
    }
    if (!st.ok()) return st;
    reason->clear();
    *driver = std::move(opened);
    return Status::Ok();
}

Status CudaSession::create(std::shared_ptr<CudaDriver> driver, int device,
                           std::unique_ptr<CudaSession>* session) {
    std::unique_ptr<CudaSession> created(new CudaSession(std::move(driver)));
    const CudaDriver& d = *created->driver_;
    Status st = d.check(d.api_->deviceGet(&created->device_, device), "cuDeviceGet");
    if (!st.ok()) return st;
    // TensorRT 里的 CUDA 用的也是这个主上下文，所以显存可以直接交给它。
    st = d.check(d.api_->devicePrimaryCtxRetain(&created->context_, created->device_),
                 "cuDevicePrimaryCtxRetain");
    if (!st.ok()) {
        created->context_ = nullptr;
        return st;
    }
    {
        const Current current(*created);
        st = current.status();
        if (st.ok()) st = d.check(d.api_->streamCreate(&created->stream_, 0), "cuStreamCreate");
    }
    if (!st.ok()) return st;
    *session = std::move(created);
    return Status::Ok();
}

CudaSession::~CudaSession() {
    if (context_ == nullptr) return;
    const CudaApi& api = *driver_->api_;
    {
        // 显卡掉线时这里的调用都会失败，没有什么可做的。
        const Current current(*this);
        if (stream_ != nullptr) api.streamSynchronize(stream_);
        for (const Buffer& buffer : buffers_) {
            api.memFree(buffer.device);
            api.memFreeHost(buffer.host);
        }
        if (stream_ != nullptr) api.streamDestroy(stream_);
    }
    api.devicePrimaryCtxRelease(device_);
}

CudaSession::Current::Current(const CudaSession& session)
    : session_(session),
      status_(session.driver_->check(session.driver_->api_->ctxPushCurrent(session.context_),
                                     "cuCtxPushCurrent")) {}

CudaSession::Current::~Current() {
    void* popped = nullptr;
    if (status_.ok()) session_.driver_->api_->ctxPopCurrent(&popped);
}

void* CudaSession::device(std::size_t index) const {
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(buffers_[index].device));
}

Status CudaSession::addBuffer(std::size_t bytes) {
    const CudaApi& api = *driver_->api_;
    buffers_.reserve(buffers_.size() + 1);  // 分配好显存以后不再抛异常
    Buffer buffer;
    buffer.bytes = bytes;
    Status st = driver_->check(api.memAlloc(&buffer.device, bytes), "cuMemAlloc");
    if (!st.ok()) return st;
    st = driver_->check(api.memAllocHost(&buffer.host, bytes), "cuMemAllocHost");
    if (!st.ok()) {
        api.memFree(buffer.device);
        return st;
    }
    buffers_.push_back(buffer);
    return Status::Ok();
}

Status CudaSession::upload(std::size_t index) {
    const Buffer& b = buffers_[index];
    return driver_->check(driver_->api_->memcpyHtoDAsync(b.device, b.host, b.bytes, stream_),
                          "cuMemcpyHtoDAsync");
}

Status CudaSession::download(std::size_t index) {
    const Buffer& b = buffers_[index];
    return driver_->check(driver_->api_->memcpyDtoHAsync(b.host, b.device, b.bytes, stream_),
                          "cuMemcpyDtoHAsync");
}

Status CudaSession::synchronize() {
    return driver_->check(driver_->api_->streamSynchronize(stream_), "cuStreamSynchronize");
}

}  // namespace infer_tensorrt
}  // namespace oi
