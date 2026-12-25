// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 假的厂商 GenTL 驱动（fake_gentl.cpp，编译成 .cti）给测试用的控制接口：插上、拔掉模拟相机，
// 让驱动和相机出各种毛病。同一个 .cti 复制成两份、按两个路径加载，就是两家互不相干的驱动。
#pragma once

#include <cstdint>

struct FakeGentl {
    // 把相机都拔掉，全部设置恢复原样。接口和相机得都关着。
    void (*reset)();

    // 插上一台相机，返回它的编号。itf 是接在哪个接口上：0 是网口（GEV），1 是 USB3（U3V），
    // 2 是两块网卡都看得到，3 是一块说不清类型的采集卡。serial 可以是空的。
    int (*plugCamera)(int itf, const char* vendor, const char* model, const char* serial);
    void (*unplug)(int camera);

    // 设一项行为，名字见下面。camera 小于 0 是设驱动本身。
    void (*set)(int camera, const char* key, std::int64_t value);
    void (*setText)(int camera, const char* key, const char* value);
    // 读一项状态。
    std::int64_t (*get)(int camera, const char* key);
};
// 驱动本身 set 的名字：
//   init_error        GCInitLib 返回这个错误
//   list_error        TLUpdateInterfaceList 返回这个错误
//   can_reopen        关掉以后还能再打开。真的驱动里有不行的，所以平时不行
//   interface_error   打开 USB3 接口时返回这个错误
//   vendor_only       只有 1.0 版标准的函数能用（没有 GCGetNumPortURLs）
//   no_alloc          DSAllocAndAnnounceBuffer 没有实现
//   min_buffers       最少要几个缓冲区
//   stream_payload    不为 0 时由驱动定每张图多少字节
//   event_error       EventGetData 返回这个错误
//   event_noise       每隔几次 EventGetData 就提前返回一次（1 是中断，2 是超时）
// 驱动本身 setText 的名字：
//   tl_vendor         写这个驱动的厂商
// 驱动本身 get 的名字：
//   loaded            传输层开着
//   opened            没关的接口、相机、流一共有几个
//   misuse            没按标准用的次数，每次都往标准错误输出写明原因
//   updates           更新过多少次相机列表
// 相机 set 的名字：
//   access            现在能不能打开（DEVICE_ACCESS_STATUS）
//   open_error        IFOpenDevice 返回这个错误
//   no_exclusive      不支持独占，只支持“控制”
//   xml               描述文件在哪：0 寄存器里，1 寄存器里而且是 zip，2 电脑上的文件（setText 设
//                     xml_file），3 先给一个用不了的网址再给寄存器里的，4 寄存器里的是坏的
//   max_read          一次最多读多少字节寄存器，0 是不限
//   no_register_zero  地址 0 读不了
//   first_id          第一帧的帧号
//   no_frame_id       不给帧号；same_frame_id 帧号总是 0
//   skip_frames       后面这么多帧相机自己丢掉
//   incomplete_frames 后面这么多帧标成不完整
//   short_frames      后面这么多帧少一截，但是没有标
//   payload_type      每帧的数据类型（PAYLOADTYPE_INFO_IDS）
//   padding           每行后面补多少字节
//   offset            图像前面空多少字节
//   format            不为 0 时缓冲区里的像素格式用这个编码，不按相机的设置
//   bare              不告诉宽、高、像素格式、数据类型
//   silent            不答话、不出图，相机还在
// 相机 get 的名字：
//   opens             被打开过多少次
//   exclusive         是用独占方式打开的
//   buffers           现在有几个缓冲区
//   streaming         正在取图

// 导出函数 oi_fake_gentl 的类型。
using FakeGentlEntry = const FakeGentl* (*)();
