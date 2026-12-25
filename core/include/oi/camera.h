// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 相机接口（由 acquire.aravis、acquire.gentl 等采集插件实现）。
// 本文件是契约文件（见 AGENTS.md 第 3 节）。
//
// 用法：
//   - 采集插件在 oi_register_plugin 里调用 Registry::addCameraDriver 注册驱动；
//   - 程序用 Registry::createCameraDriver 拿到驱动，enumerate() 列出相机，open() 打开一台，
//     setFeature() 配置参数，start() 之后反复 grab() 取图，把图放进流程的输入（例如 input.image）
//     再运行流程。
// 取图在流程外面做：一台相机在整个运行期间只打开一次，触发模式下等待超时是正常情况，
// 这些都不适合放进每次检测都执行一遍的算子里。
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "oi/status.h"
#include "oi/types.h"

namespace oi {

// 驱动的元数据，Registry::addCameraDriver 用它查重和检查许可证。
struct CameraDriverInfo {
    std::string name;     // 唯一名称，以 "acquire." 开头，例如 "acquire.aravis"
    std::string version;  // 插件的语义化版本号
    std::string license;  // 插件及其链接、加载的全部组件的 SPDX 许可证表达式
    std::string summary;  // 一句话说明，例如支持哪些接口（GigE Vision、USB3 Vision）
};

// enumerate() 找到的一台相机。
struct CameraDeviceInfo {
    // 在这个驱动里唯一、相机重新上电后不变的 ID，open() 用它。用“厂商-型号-序列号”。
    std::string id;
    std::string vendor;
    std::string model;
    std::string serial;
    // 接口："gige"、"usb3"、"cxp"（CoaXPress）、"cl"（Camera Link）、"clhs"（Camera Link HS）；
    // 别的或者驱动不知道的写 "other"；模拟相机用 "sim"。
    std::string transport;
    std::string address;  // GigE 相机的 IP 地址；没有时为空
    // Ok：找到了，能用（本进程正开着的也是 Ok）。不是 Ok：找到了但是现在打不开，message 写明原因，
    // 让人知道相机接上了、差什么：
    // - kFailedPrecondition：系统里的驱动或权限不对，例如 Windows 上 USB3 相机没装 WinUSB 驱动，
    //   Linux 上没有读写这个 USB 设备的权限；
    // - kUnavailable：被别的程序占着；
    // - 其它：别的原因，看 message。
    // 驱动查不出来时写 Ok，等 open() 报错。
    Status problem;
};

// open() 的参数。
struct CameraOpenSpec {
    // CameraDeviceInfo::id。GigE 相机也可以写 IP 地址，驱动支持时按地址打开。
    std::string id;
    // 驱动内部的帧缓冲区个数，0 表示用驱动的默认值。
    int buffer_count = 0;
    // 驱动专用的选项，键名写成 "<驱动短名>.<选项>"，例如 "aravis.packet_resend"。
    // 规则和 ModelSpec::options 相同：驱动只看自己前缀的键，自己前缀下不认识的键 open() 返回
    // kInvalidArgument，别的前缀的键忽略。
    std::map<std::string, std::string> options;
};

// 一帧图像和它的附加信息。
struct Frame {
    // 像素格式按 docs/ARCHITECTURE.md“相机”一节转换：Mono8 是 U8 单通道；Mono10、12、14、16 是
    // U16 单通道，数值左移到 16 位的高位（Mono12 的 4095 变成 65520）；彩色是 U8 三通道 B、G、R。
    // camera_id 是 CameraDeviceInfo::id；timestamp_ns 是主机收到这一帧时 std::chrono::steady_clock
    // 的读数（纳秒），可以和同一进程里别的 steady_clock 时间相减。
    Image image;
    // 相机给的帧号（GigE Vision、USB3 Vision 的 block ID），不连续说明中间有帧丢了；相机不提供时为
    // 0。 USB3 Vision 从 0 开始数，驱动加 1，让 0 只表示不提供。
    std::uint64_t frame_id = 0;
    // 相机自己的时钟给的时间戳，单位纳秒（驱动按相机的时钟频率换算）。相机不提供、或者驱动换算
    // 不了时为 0。不同相机的时钟互不同步，除非用 PTP 等方式同步过。
    std::uint64_t device_timestamp = 0;
};

// 一个数值特性现在能设成什么（ICamera::getFeatureRange）。
struct CameraFeatureRange {
    double min = 0.0;  // 相机没写明时是负无穷大
    double max = 0.0;  // 相机没写明时是正无穷大
    // 能设的值从 min 起每隔 step 一个；0 表示连续的，或者相机没写明。
    double step = 0.0;
    std::string unit;  // 相机写的单位，例如 "us"、"dB"，照原样；没写时为空
};

// 一台打开的相机。实例不是线程安全的：同一时间只能有一个线程调用它的方法。
// 不同的相机实例（同一个驱动或不同驱动打开的）可以在不同线程里同时使用，多台相机就是这样并行取图的；
// 驱动负责保护它内部共享的状态。
// 析构时停止采集并关闭相机。grab() 交出的 Image 在相机析构以后仍然有效。
class ICamera {
public:
    virtual ~ICamera() = default;

    virtual CameraDeviceInfo device() const = 0;

    // 按 GenICam 标准特性名（SFNC）读写相机参数，例如 "ExposureTime"、"Gain"、"TriggerMode"、
    // "TriggerSource"、"PixelFormat"、"Width"。值一律用字符串：整数和浮点数写成十进制，枚举写
    // 枚举项的名字（例如 "On"、"Line0"、"Mono8"），布尔写 "true" 或 "false"。
    // 相机没有这个特性返回 kNotFound；值的格式不对或超出范围返回 kInvalidArgument；
    // 当前不可写（例如采集中改 Width）返回 kFailedPrecondition。
    virtual Status setFeature(const std::string& name, const std::string& value) = 0;
    virtual Status getFeature(const std::string& name, std::string* value) = 0;
    // 数值特性（整数、浮点数）现在能设的范围，界面拿它画滑块。别的参数改了范围可能跟着变（例如曝光时间
    // 的上限随帧率变），改完要重新取。采集中也能调用。
    // 相机没有这个特性返回 kNotFound；不是数值返回 kInvalidArgument；驱动不会取范围返回
    // kFailedPrecondition（没有实现这个方法的驱动就是这样）。
    virtual Status getFeatureRange(const std::string& name, CameraFeatureRange* /*out*/) {
        return {StatusCode::kFailedPrecondition,
                "the camera driver cannot tell the range of '" + name + "'"};
    }
    // 执行命令类特性，例如 "TriggerSoftware"（软件触发一次）。
    virtual Status executeCommand(const std::string& name) = 0;

    // 开始采集：准备缓冲区并发出 AcquisitionStart。已经开始时返回 kFailedPrecondition；
    // 相机当前的 PixelFormat 驱动不支持时返回 kInvalidArgument。
    // 采集期间不能改的参数（例如 Width、PixelFormat）要在 start() 之前设好。
    virtual Status start() = 0;
    // 停止采集。没有开始时什么都不做，返回 Ok。
    virtual Status stop() = 0;

    // 等下一帧，最多等 timeout_ms 毫秒；0 表示不等，只取已经到达的帧。
    // - 超时返回 kDeadlineExceeded。触发模式下没有触发信号时这是正常情况，接着再调用即可。
    // - 没有 start() 返回 kFailedPrecondition。
    // - 相机断开或者不再响应返回 kUnavailable，这时要析构这个实例，重新 open()。
    // - 不完整的帧（丢包）驱动直接丢掉，不交给调用方；调用方从 frame_id 不连续发现丢帧。
    // 驱动可以把内部缓冲区零拷贝地交给 out->image，等最后一个引用释放时再收回。所以长时间拿着很多帧
    // 会让驱动没有空的缓冲区，之后的帧被丢掉。
    virtual Status grab(int timeout_ms, Frame* out) = 0;
};

// 相机驱动：一种取图方式，例如用 Aravis 直连 GigE Vision、USB3 Vision 相机。
// 同一个驱动实例的方法不要从多个线程同时调用；不同的驱动实例可以。
class ICameraDriver {
public:
    virtual ~ICameraDriver() = default;

    virtual CameraDriverInfo info() const = 0;

    // 本机是否具备所需的运行库（例如没有装任何厂商的 GenTL 驱动时，acquire.gentl 为 false）。
    // 不访问相机，应当很快返回。
    virtual bool available() const = 0;

    // 列出这个驱动能找到的相机，*out 先清空。GigE 相机要发广播再等回应，可能要几百毫秒。
    // 有一部分查不了时（例如几个厂商的 GenTL 驱动里坏了一个）返回错误，*out 里留着已经找到的，
    // 调用方照样可以用它们。
    virtual Status enumerate(std::vector<CameraDeviceInfo>* out) = 0;

    // 打开一台相机。同一台相机同时只能打开一次。找不到返回 kNotFound；已经被本进程或别的程序
    // 打开返回 kUnavailable；buffer_count 为负数或 options 有误返回 kInvalidArgument。
    // 打开的相机可以比驱动对象活得久（宿主不卸载插件）。
    virtual Status open(const CameraOpenSpec& spec, std::unique_ptr<ICamera>* out) = 0;
};

// 工厂函数只构造对象，不能连接相机，也不要做耗时的初始化：注册时会调用一次取 info()。
using CameraDriverFactory = std::unique_ptr<ICameraDriver> (*)();

}  // namespace oi
