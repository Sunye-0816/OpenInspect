// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 假的 libusb（fake_libusb.cpp）给测试用的控制接口：插上、拔掉模拟的 USB3 Vision 相机，让它出
// 各种毛病。测试先加载这个假的动态库，再加载 acquire.aravis 插件，Aravis 和插件里的 libusb 函数就
// 都由它提供。
#pragma once

#include <cstdint>

struct FakeUsb {
    // 把所有设备都拔掉（通知到）。
    void (*reset)();

    // 插上一台设备，返回它的编号。
    int (*plugCamera)(const char* vendor, const char* product, const char* serial);
    // 普通的 USB 摄像头：设备类别和 USB3 Vision 相机一样，接口不一样。
    int (*plugWebcam)();

    // 拔掉。notify 为 false 时系统不通知（没有热插拔事件），只是所有传输都报“没有设备”。
    void (*unplug)(int device, bool notify);

    // 设一项行为，名字见下面。
    void (*set)(int device, const char* key, std::int64_t value);
    // 读一项状态。
    std::int64_t (*get)(int device, const char* key);
};
// set 的名字：
//   open_error    不为 0 时 libusb_open 返回这个错误
//   claim_error   不为 0 时占用接口返回这个错误（Linux 上相机被别的程序占着）
//   config_error  不为 0 时读配置描述符返回这个错误
//   req_payload   不小于 0 时相机报的每帧字节数用这个值，不按图像大小算
//   short_frames  后面这么多帧的图像数据少 short_bytes 个字节
//   skip_frames   后面这么多帧相机自己丢掉，不发出来
//   silent        不为 0 时相机不答复、不出图，设备还在
// get 的名字：
//   opens         被打开过多少次
//   handles       现在有几个句柄开着
//   stream_starts 开始取图多少次
//   streaming     正在取图

// 导出函数 oi_fake_usb 的类型。
using FakeUsbEntry = const FakeUsb* (*)();
