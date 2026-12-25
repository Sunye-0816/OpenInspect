// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一台相机的取图：准备缓冲区，一个线程等驱动的“新图”事件，记下到达时间，排进队列给 grab() 取。
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "oi/camera_pixels.h"
#include "oi/status.h"
#include "producer.h"

namespace oi {
namespace acquire_gentl {

// 驱动交来的一块缓冲区。用完要还回去（Stream::giveBack）。
struct FilledBuffer {
    gentl::Handle buffer = nullptr;
    std::int64_t arrival_ns = 0;  // 收到时 steady_clock 的读数
};

// 缓冲区里的图像，指针指着驱动的内存，还回缓冲区以后就不能用了。
struct ImageView {
    camera_pixels::PixelFormat format = camera_pixels::PixelFormat::kMono8;
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
    std::size_t stride = 0;  // 0 是一行紧挨一行
    int width = 0;
    int height = 0;
    std::uint64_t frame_id = 0;          // 相机给的原样
    bool has_frame_id = false;           // 相机没给时为 false
    std::uint64_t device_timestamp = 0;  // 纳秒，相机没给时为 0
};

// 开始取图时相机的设置。驱动没有逐张说明时按它算。
struct StreamSettings {
    camera_pixels::PixelFormat format = camera_pixels::PixelFormat::kMono8;
    int width = 0;
    int height = 0;
    std::uint64_t payload = 0;  // 相机说的每张多少字节，0 是没说
    int buffer_count = 0;
};

class Stream {
public:
    explicit Stream(const DeviceModule& device);
    ~Stream();
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;

    // 准备好缓冲区，驱动开始收图。之后再让相机开始出图。
    Status start(const StreamSettings& settings);
    // 停下，放掉缓冲区。相机先停。
    void stop();

    // 等下一块缓冲区。超时返回 kDeadlineExceeded，收图的线程坏掉了返回 kUnavailable。
    Status wait(std::chrono::steady_clock::time_point deadline, FilledBuffer* out);
    void giveBack(const FilledBuffer& filled);

    // 看缓冲区里是什么。
    // kOk 而且 out->data 不为空：有一张完整的图。
    // kOk 而 out->data 为空：这块不用，它不完整，或者里面没有图。
    // 不是 kOk：这种数据永远处理不了，例如相机发的是压缩过的图。
    Status view(const FilledBuffer& filled, ImageView* out) const;

private:
    Status announceBuffers(std::size_t payload, int count);
    void receive();
    InfoCall streamInfo(gentl::InfoCommand what) const;
    InfoCall bufferInfo(gentl::Handle buffer, gentl::InfoCommand what) const;
    Status viewPart(gentl::Handle buffer, ImageView* out) const;
    Status setFormat(std::uint64_t code, std::uint64_t name_space, ImageView* out) const;

    const DeviceModule& device_;
    const gentl::Api& api_;
    StreamSettings settings_;
    std::uint64_t timestamp_frequency_ = 0;
    gentl::Handle stream_ = nullptr;
    gentl::Handle event_ = nullptr;
    bool acquiring_ = false;
    std::vector<gentl::Handle> buffers_;
    std::vector<std::vector<std::uint8_t>> memory_;  // 驱动不会自己分配时用
    std::size_t event_size_ = 0;

    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable arrived_;
    std::deque<FilledBuffer> filled_;
    bool stopping_ = false;
    Status failure_;  // 收图的线程为什么停了
};

}  // namespace acquire_gentl
}  // namespace oi
