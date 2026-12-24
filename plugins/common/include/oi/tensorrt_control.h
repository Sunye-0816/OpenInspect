// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 程序和 infer.tensorrt 插件之间的约定：运行库在哪、开没开、现在能不能用。
//
// 运行库（TensorRT for
// RTX）不随软件分发，由用户在界面里装到数据目录里，装好以后默认是关的，所以要由
// 程序告诉插件。插件除了 plugin_api.h 规定的两个函数，另外导出下面两个；程序加载插件以后，用
// oi::loadLibrary 按同一个路径取得句柄，再用 oi::findSymbol 找。插件和程序要用同一套编译器编译，同
// plugin_api.h。 不调用 kConfigureSymbol 时，插件在自己旁边的 tensorrt/
// 目录里找运行库，找到就能用（oi_cli 和开发时用）。
#pragma once

#include <string>
#include <vector>

namespace oi {
namespace tensorrt {

struct Settings {
    bool enabled = false;     // 关着时 available() 为 false，"auto" 会改选别的后端
    std::string runtime_dir;  // 运行库所在的目录，UTF-8
    std::string cache_dir;    // 编译好的模型存在哪，UTF-8；空表示不存
};

// 能用的显卡，写法同 Device::architecture。TensorRT for RTX 在 GTX 16、RTX 20 系列（代号 Turing）上
// 不支持 32 位浮点的矩阵乘法，模型要给它们单独编译一份：
// https://docs.nvidia.com/deeplearning/tensorrt-rtx/latest/getting-started/support-matrix.html
// 两者之间的 80 是服务器上的 A100，不支持。
constexpr int kTuring = 75;
constexpr int kFirstAmpere = 86;  // RTX 30 系列

struct Device {
    int index = 0;           // CUDA 的设备编号，ModelSpec::device 写成 "gpu:<index>"
    std::string name;        // 例如 "NVIDIA GeForce RTX 4060"
    int architecture = 0;    // CUDA 的计算能力，8.6 记为 86
    bool supported = false;  // GTX 16、RTX 20 系列以后的才支持
};

// 用不了的原因，取值同 docs/api/service-api.md 3.25 里检查步骤的 reason。
constexpr char kRuntimeMissing[] = "runtime_missing";  // 目录里没有运行库
constexpr char kRuntimeBroken[] = "runtime_broken";  // 有，但是加载不了，或者版本不对
constexpr char kGpuNotAccessible[] = "gpu_not_accessible";  // 没有驱动，或者这个进程用不了显卡
constexpr char kDriverTooOld[] = "driver_too_old";
constexpr char kNotSupported[] = "not_supported";  // 有显卡，都比 GTX 16 系列早

struct Probe {
    std::string reason;   // 能用时为空，否则是上面的一个
    std::string message;  // 英文说明，能用时为空
    std::string runtime_version, driver_version;
    std::vector<Device> devices;
};

// 改设置，对之后调用的 available() 和 load() 起作用，已经加载的模型不受影响。运行库加载以后不能换
// 目录：进程里只认第一次加载成功的那个。线程安全。
using ConfigureFn = void (*)(const Settings* settings);
constexpr char kConfigureSymbol[] = "oi_infer_tensorrt_configure";

// 不管开没开，看看运行库和显卡能不能用。第一次会加载运行库。线程安全。
using ProbeFn = void (*)(Probe* probe);
constexpr char kProbeSymbol[] = "oi_infer_tensorrt_probe";

// load()、infer() 因为显存不够失败时，Status 的消息以它开头，程序可以据此提示。
constexpr char kOutOfMemoryPrefix[] = "out of GPU memory";

}  // namespace tensorrt
}  // namespace oi
