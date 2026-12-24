// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 把编译好的模型存在磁盘上，下次加载不用再编译。内容带校验值：断电写了一半、磁盘出错的文件当作没有，
// 不会交给 TensorRT。
#pragma once

#include <cstdint>
#include <string>

#include "oi/status.h"

namespace oi {
namespace infer_tensorrt {

// 文件内容的指纹（128 位，写成 32 个十六进制字符）。只用来认出内容变没变，不防有意伪造。
std::string fingerprint(const std::string& data);

class EngineCache {
public:
    // dir 为空时什么都不存。目录不在时第一次存的时候新建。
    explicit EngineCache(std::string dir) : dir_(std::move(dir)) {}

    // key 是任意字符串，写清楚内容由哪些东西决定。没有、坏了、是别的 key 的，都返回 false。
    bool read(const std::string& key, std::string* data) const;
    // 存不下只影响下次加载的速度，调用方不当作错误。
    Status write(const std::string& key, const std::string& data) const;
    void remove(const std::string& key) const;

    // 总共超过 max_bytes 时，从最久没用的删起。
    void prune(std::uint64_t max_bytes) const;

private:
    std::string dir_;
};

}  // namespace infer_tensorrt
}  // namespace oi
