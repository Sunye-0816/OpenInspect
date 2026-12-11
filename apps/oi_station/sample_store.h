// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 样图（docs/api/service-api.md 3.12）：工程师传上来试跑用的图，只放在内存里。张数和像素的总字节数
// 有上限，放不下时丢掉最早传的；编号从 1 开始递增，服务重启后重新从 1 开始。线程安全。
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "oi/types.h"

namespace oi {
namespace station {

struct Sample {
    std::uint64_t id = 0;
    std::string name;         // 给人看的名字，一般是文件名；没给时为空
    std::string uploaded_by;  // 传的人
    std::string time;         // 传的时间（RFC 3339 本地时间）
    Image image;              // 取出来的和这里共享缓冲区，不拷贝像素
};

// 一张样图算多少字节：宽 × 高 × 通道数 × 样本字节数。
std::uint64_t sampleBytes(const Image& image);

class SampleStore {
public:
    static constexpr std::size_t kDefaultMaxCount = 16;
    static constexpr std::uint64_t kDefaultMaxBytes = std::uint64_t{1} << 30;  // 1 GiB

    explicit SampleStore(std::size_t max_count = kDefaultMaxCount,
                         std::uint64_t max_bytes = kDefaultMaxBytes);

    // 放进一张，编号由这里给（不管 sample.id），返回放进去的这张。先从最早传的丢起，直到张数和
    // 字节数都放得下；一张就超过 max_bytes 时丢光别的，只留它。
    Sample add(Sample sample);

    // 编号为 id 的样图；不在时返回 false。
    bool find(std::uint64_t id, Sample* out) const;

    // 全部样图，从新到旧。
    std::vector<Sample> list() const;

    // 删掉编号为 id 的；本来就不在时什么都不做。
    void remove(std::uint64_t id);

    // 现在的像素总字节数。
    std::uint64_t totalBytes() const;

private:
    const std::size_t max_count_;
    const std::uint64_t max_bytes_;
    mutable std::mutex mutex_;
    std::deque<Sample> samples_;  // 从旧到新
    std::uint64_t next_id_ = 1;
    std::uint64_t total_bytes_ = 0;
};

}  // namespace station
}  // namespace oi
