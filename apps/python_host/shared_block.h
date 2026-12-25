// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一块和别的进程共用的内存，图像从这里过，不走管道（任务 045）。
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "oi/status.h"

namespace oi {
namespace python {

class SharedBlock {
public:
    // 建一块，内容是 0，名字是随机的。
    static Status create(std::size_t size, std::unique_ptr<SharedBlock>* out);

    ~SharedBlock();
    SharedBlock(const SharedBlock&) = delete;
    SharedBlock& operator=(const SharedBlock&) = delete;

    const std::string& name() const { return name_; }
    std::uint8_t* data() const { return data_; }
    std::size_t size() const { return size_; }

    // 对方已经打开了：名字可以删掉，内存两边都还能用。这样服务崩溃时 macOS、Linux 上不会留下
    // 没人要的内存；Windows 上没人用了系统自己收，什么也不做。
    void dropName();

private:
    SharedBlock() = default;

    std::string name_;
    std::uint8_t* data_ = nullptr;
    std::size_t size_ = 0;
#if defined(_WIN32)
    void* mapping_ = nullptr;
#else
    bool named_ = false;
#endif
};

}  // namespace python
}  // namespace oi
