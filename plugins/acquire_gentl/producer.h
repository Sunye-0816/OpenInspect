// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 找相机厂商的 GenTL 驱动（.cti 文件）、加载它们、列出和打开相机。
//
// GenTL 分四层，外层关了里层也就没了：驱动（库） → 传输层 TL → 接口（一块网卡、一个 USB 控制器）
// → 相机。接口和相机用 shared_ptr 数着，最后一个用完的人关掉它，厂商自己的软件就能接着用相机。
//
// 驱动和传输层打开以后到程序退出都不关：有的厂商的驱动关了以后，在同一个进程里再也打不开（别的软件也有
// 同样的选项，例如 Aurora Vision Studio 的“Keep System Modules Alive”）。只开着它们不占用相机。
//
// 名字带 Locked 的函数，和放掉这里返回的对象，都要先拿 gentlMutex()：标准规定更新相机列表不能同时
// 做两次，关的时候也不能有人正要打开。取图不用拿这把锁。
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "gentl_api.h"
#include "oi/camera.h"
#include "oi/status.h"

namespace oi {
namespace acquire_gentl {

std::mutex& gentlMutex();

// 要加载哪些 .cti：环境变量 OI_GENTL_PATH，没有设时按 GENICAM_GENTL64_PATH（厂商软件安装时写的）。
// 里面是一串目录，也可以直接写文件。只看文件在不在，不加载。
std::vector<std::string> findProducerFiles();

// 驱动给的字不一定是 UTF-8（中文 Windows 上可能是 GBK）：转成 UTF-8，去掉控制字符和两头的空格。
std::string cleanText(const std::string& text);

// 一个加载好的驱动，加载以后不卸载。
class Producer {
public:
    // 同一个文件只加载一次。
    static Status loadLocked(const std::string& path, std::shared_ptr<Producer>* out);

    const gentl::Api& api() const { return api_; }
    const std::string& path() const { return path_; }

    // 把刚才出错的调用换成 Status，带上驱动自己写的原因。要在出错的线程里马上调用。
    Status error(gentl::Error code, const std::string& what) const;

private:
    friend class TransportLayer;

    std::string path_;
    gentl::Api api_;
    std::shared_ptr<class TransportLayer> opened_;
};

// 查信息（*GetInfo）。call 的参数是 (类型, 缓冲区, 大小)。查不到时返回 false。
using InfoCall = std::function<gentl::Error(gentl::DataType*, void*, std::size_t*)>;
bool readText(const InfoCall& call, std::string* out);
bool readNumber(const InfoCall& call, std::uint64_t* out);

// 打开的传输层。
class TransportLayer {
public:
    // 开过的直接用。
    static Status openLocked(const std::shared_ptr<Producer>& producer,
                             std::shared_ptr<TransportLayer>* out);
    // 驱动出错了，没有人在用时关掉，下次重新打开。
    static void dropLocked(std::shared_ptr<TransportLayer> tl);
    ~TransportLayer();
    TransportLayer(const TransportLayer&) = delete;
    TransportLayer& operator=(const TransportLayer&) = delete;

    const Producer& producer() const { return *producer_; }
    const gentl::Api& api() const { return producer_->api(); }
    gentl::Handle handle() const { return handle_; }
    const std::string& vendor() const { return vendor_; }

private:
    friend class InterfaceModule;
    explicit TransportLayer(std::shared_ptr<Producer> producer) : producer_(std::move(producer)) {}

    std::shared_ptr<Producer> producer_;
    gentl::Handle handle_ = nullptr;
    std::string vendor_;
    std::map<std::string, std::weak_ptr<class InterfaceModule>> interfaces_;
};

// 打开的接口。
class InterfaceModule {
public:
    static Status openLocked(const std::shared_ptr<TransportLayer>& tl, const std::string& id,
                             std::shared_ptr<InterfaceModule>* out);
    ~InterfaceModule();
    InterfaceModule(const InterfaceModule&) = delete;
    InterfaceModule& operator=(const InterfaceModule&) = delete;

    const TransportLayer& tl() const { return *tl_; }
    const Producer& producer() const { return tl_->producer(); }
    const gentl::Api& api() const { return tl_->api(); }
    gentl::Handle handle() const { return handle_; }
    const std::string& id() const { return id_; }
    const std::string& type() const { return type_; }

private:
    InterfaceModule(std::shared_ptr<TransportLayer> tl, std::string id)
        : tl_(std::move(tl)), id_(std::move(id)) {}

    std::shared_ptr<TransportLayer> tl_;
    std::string id_;
    std::string type_;  // "GEV"、"U3V" 等
    gentl::Handle handle_ = nullptr;
};

// 打开的相机。
class DeviceModule {
public:
    ~DeviceModule();
    DeviceModule(const DeviceModule&) = delete;
    DeviceModule& operator=(const DeviceModule&) = delete;

    const Producer& producer() const { return itf_->producer(); }
    const gentl::Api& api() const { return itf_->api(); }
    gentl::Handle handle() const { return handle_; }
    gentl::Handle port() const { return port_; }  // 读写相机寄存器用
    const CameraDeviceInfo& info() const { return info_; }

private:
    friend Status openDeviceLocked(const std::string& id, std::unique_ptr<DeviceModule>* out);
    DeviceModule(std::shared_ptr<InterfaceModule> itf, CameraDeviceInfo info)
        : itf_(std::move(itf)), info_(std::move(info)) {}

    std::shared_ptr<InterfaceModule> itf_;
    CameraDeviceInfo info_;
    gentl::Handle handle_ = nullptr;
    gentl::Handle port_ = nullptr;
};

// 列出全部驱动找到的相机，同一台只列一次。
// 有的驱动出错时返回错误，写明是哪些；out 里仍有别的驱动找到的。
Status listDevicesLocked(std::vector<CameraDeviceInfo>* out);

// 打开一台相机。id 是 CameraDeviceInfo::id，也可以是驱动自己给的 ID。
Status openDeviceLocked(const std::string& id, std::unique_ptr<DeviceModule>* out);

}  // namespace acquire_gentl
}  // namespace oi
