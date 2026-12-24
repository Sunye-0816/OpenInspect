// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 显卡加速（docs/api/service-api.md 3.25）：显卡能不能用、运行库装没装、开没开，并告诉
// infer.tensorrt 插件（oi/tensorrt_control.h）。运行库是用户自己下载的 NVIDIA
// 的文件，不随软件分发。
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "api_json.h"
#include "oi/status.h"
#include "oi/tensorrt_control.h"
#include "training_setup.h"
#include "upload_store.h"

namespace oi {
namespace station {

// 该装哪个运行库文件：PyPI 上的 wheel。跟着软件走，要和编译插件用的版本一致。
struct RuntimePackage {
    std::string version;  // 空表示这个系统不支持
    std::string file, sha256;
    std::uint64_t size_bytes = 0;
    std::vector<std::string> libraries;  // 从里面取的动态库，不带目录
    std::string path;                    // 在 PyPI 和镜像上的路径
};
RuntimePackage defaultRuntimePackage();

// infer.tensorrt 插件导出的两个函数，没有这个插件时都是空的。
struct AccelerationPlugin {
    std::function<void(const tensorrt::Settings&)> configure;
    std::function<void(tensorrt::Probe*)> probe;
};
// 从插件目录里找。插件要已经由 PluginLoader 加载好。
AccelerationPlugin findAccelerationPlugin(const std::string& plugin_dir);

struct AccelerationOptions {
    std::string data_dir;  // UTF-8 路径；空表示没有，显卡加速用不了
    AccelerationPlugin plugin;
    RuntimePackage package = defaultRuntimePackage();
    UploadStore* uploads = nullptr;                            // 要比 Acceleration 活得久
    std::uint64_t keep_free_bytes = std::uint64_t{512} << 20;  // 装完以后盘上至少还要剩这么多
    // 只有测试会改。
    std::function<std::uint64_t(const std::string& utf8_dir)> free_bytes = freeDiskBytes;
    std::function<std::vector<GpuInfo>(const std::string& work_dir)> find_gpus = findNvidiaGpus;
    std::function<std::chrono::system_clock::time_point()> clock;  // 空时用系统时钟
};

// 线程安全。改设置的几个（setEnabled、install、remove）由调用方保证没有在运行、试跑、检查。
//
// 设置记在数据目录的 acceleration.json 里：
//   {"format": "openinspect.acceleration", "version": 1, "enabled": false,
//    "runtime": {"version", "dir", "installed_by", "installed_at", "files": [{"name", "size_bytes",
//                "sha256"}]},
//    "passed": {"gpu", "driver", "runtime"}}
// dir 是 acceleration/ 下的目录名，每装一次换一个：Windows
// 上加载过的动态库在服务退出以前删不掉，也换不掉。passed 是上次显卡检查通过时的样子。
class Acceleration {
public:
    explicit Acceleration(AccelerationOptions options);

    // 服务启动时调用一次：清掉没用的目录；开着时核对运行库的文件（要读一遍，一两秒），告诉插件。
    void start();

    // GET /api/v1/acceleration 的正文。
    Json toJson();
    std::string state();
    // 第一块能用的显卡的名字；没有能用的时为空。
    std::string gpuName();

    // 打开、关掉。本来就是这样时 *changed 为 false。出错时 *reason 是接口文档里的 reason。
    Status setEnabled(bool enabled, bool* changed, std::string* reason);
    // 装上传好的文件，装好以后是关着的。
    Status install(const std::string& upload, const std::string& user, std::string* reason);
    // 关掉，删掉运行库和编译好的模型。*version 是删掉的版本，本来就没装时为空。
    Status remove(std::string* version);

    // 开始运行以前调用：重新看一眼显卡，它不见了就改用 CPU。没打开时什么都不做，返回 false。
    bool prepareRun();

    // 给开机后自动开始运行用：服务可能比显卡驱动先起来，不等的话会一直用 CPU 跑到下一次开始运行。
    // 开着加速却找不到显卡时每秒再看一次，找到了，或者等够了 timeout 才返回。
    void waitForGpu(std::chrono::milliseconds timeout);

    // 下面三个给显卡检查（acceleration_check.h）用，按顺序调用，检查时不会有别的改动。
    // 重新看一眼显卡，返回用不了的原因：no_gpu、driver_too_old、not_supported，能用时为空。
    std::string checkGpu(GpuInfo* gpu);
    // 核对运行库的每个文件，让插件加载它，暂时打开，编译好的模型先存在 cache_dir。出错时 *reason 是
    // 3.25 里检查步骤的 reason。
    Status checkRuntime(const std::string& cache_dir, std::string* version, std::string* reason);
    // 检查完了：开关恢复原样，删掉 cache_dir。passed 为 true 时记下来，编译好的模型留着用。
    void endCheck(bool passed, const std::string& cache_dir);

private:
    struct Snapshot;

    void refreshGpu(std::chrono::seconds max_age);
    Snapshot snapshot();
    void configurePlugin();
    Status unpack(const std::string& wheel, const std::string& dir, Json* files) const;
    Status verify(const Json& runtime) const;
    Status save(const Json& settings);
    std::string runtimeDir(const Json& runtime) const;
    std::string cacheDir() const;

    const AccelerationOptions options_;
    mutable std::mutex mutex_;  // 保护下面这些
    Json settings_;             // acceleration.json 的内容
    Status damaged_;            // 核对运行库的结果
    GpuInfo gpu_;               // 名字为空表示没找到
    std::mutex gpu_mutex_;      // 同一时间只查一次显卡，在 mutex_ 之前拿
    std::chrono::steady_clock::time_point gpu_checked_;
    bool gpu_known_ = false;
};

}  // namespace station
}  // namespace oi
