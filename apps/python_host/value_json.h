// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 端口的值和 JSON 互相转换，图像放在共享内存里（任务 045）。
// 写法见 python/openinspect/codec.py 的开头。
#pragma once

#include <cstddef>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include <vector>

#include "oi/status.h"
#include "oi/types.h"

namespace oi {
namespace python {

using Json = nlohmann::json;

// 记下要送过去的图，排好位置，最后一起拷进共享内存。只记着指针，write() 以前原来的图要一直在。
class ImageWriter {
public:
    // 返回图的 JSON，空图是 null。
    Json add(const Image& image);
    // 一共要多少字节。
    std::size_t size() const { return size_; }
    void write(std::uint8_t* memory) const;

private:
    std::vector<std::pair<std::size_t, const Image*>> images_;
    std::size_t size_ = 0;
};

Json encodeValue(const Value& value, ImageWriter* images);

// type 是 PortDef::type 的写法。图从 memory 开始的 size 个字节里拷出来。对方写错了（类型不对、
// 图超出这块内存）返回 kInternal，不会读到外面去。
Status decodeValue(const std::string& type, const Json& json, const std::uint8_t* memory,
                   std::size_t size, Value* out);

}  // namespace python
}  // namespace oi
