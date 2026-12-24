// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 显卡驱动自带的 CUDA
// 接口里要用的那几个：找显卡、分配显存、拷贝。驱动装好以后系统里就有这个库，运行时加载，
// 不链接，也不另带 CUDA 库。函数的声明是按 NVIDIA 公开的文档自己写的
// （https://docs.nvidia.com/cuda/cuda-driver-api/），不用 CUDA 的头文件。
#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "oi/status.h"
#include "oi/tensorrt_control.h"

namespace oi {
namespace infer_tensorrt {

// 驱动至少要支持的 CUDA 版本，写法同 cuDriverGetVersion：12.9 记为 12090。和运行库编译时用的一致。
constexpr int kMinCudaVersion = 12090;

struct CudaApi;  // 函数表，见 cuda_driver.cpp

// 加载好的驱动。线程安全。
class CudaDriver {
public:
    // 这个系统上驱动的库可能在的位置。
    static std::vector<std::string> systemLibraries();

    // libraries 里第一个存在的就是驱动。失败时 *reason 是 tensorrt_control.h
    // 里的一个原因。没有显卡、显卡都太旧时 不算失败，看 devices()。
    static Status open(const std::vector<std::string>& libraries,
                       std::shared_ptr<CudaDriver>* driver, std::string* reason);
    ~CudaDriver();

    const std::string& version() const { return version_; }  // 驱动支持的 CUDA 版本，如 "12.9"
    const std::vector<tensorrt::Device>& devices() const { return devices_; }

private:
    friend class CudaSession;
    CudaDriver();

    // 把 CUDA 的错误码转成 Status，显存不够的消息以 tensorrt::kOutOfMemoryPrefix 开头。
    Status check(int result, const char* what) const;

    std::unique_ptr<CudaApi> api_;
    std::string version_;
    std::vector<tensorrt::Device> devices_;
};

// 一个模型在一块显卡上用的东西：执行队列，和成对的内存、显存。不是线程安全的，但是可以在这个线程建、在那个线程用。
class CudaSession {
public:
    static Status create(std::shared_ptr<CudaDriver> driver, int device,
                         std::unique_ptr<CudaSession>* session);
    ~CudaSession();  // 等队列里的做完，再全部释放
    CudaSession(const CudaSession&) = delete;
    CudaSession& operator=(const CudaSession&) = delete;

    // 活着的时候，这个线程里的 CUDA 调用（包括 TensorRT 自己的）都用这块显卡。下面几个函数和
    // TensorRT 的调用都要在它的作用域里，不能跨线程。
    class Current {
    public:
        explicit Current(const CudaSession& session);
        ~Current();
        Current(const Current&) = delete;
        Current& operator=(const Current&) = delete;
        const Status& status() const { return status_; }

    private:
        const CudaSession& session_;
        Status status_;
    };

    void* stream() const { return stream_; }  // 就是 cudaStream_t

    // 加一对大小一样的内存和显存，内存是固定住的，拷贝快。编号从 0 开始依次加一。
    Status addBuffer(std::size_t bytes);
    void* host(std::size_t index) const { return buffers_[index].host; }
    void* device(std::size_t index) const;

    // 排进队列就返回；synchronize 等排进去的全部做完，返回其中出的错。
    Status upload(std::size_t index);
    Status download(std::size_t index);
    Status synchronize();

private:
    struct Buffer {
        void* host = nullptr;
        unsigned long long device = 0;
        std::size_t bytes = 0;
    };

    explicit CudaSession(std::shared_ptr<CudaDriver> driver) : driver_(std::move(driver)) {}

    std::shared_ptr<CudaDriver> driver_;
    int device_ = 0;
    void* context_ = nullptr;
    void* stream_ = nullptr;
    std::vector<Buffer> buffers_;
};

}  // namespace infer_tensorrt
}  // namespace oi
