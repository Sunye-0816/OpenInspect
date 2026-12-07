// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <map>
#include <string>

#include "oi/types.h"

namespace oi {

// 一次检测过程中所有算子共享的键值表。
// 上游算子写入自己的输出端口，下游算子读取。
// 键名格式为 "<节点ID>.<端口名>"，例如 "locate.pose"。
class Context {
public:
    void set(const std::string& key, Value value) { slots_[key] = std::move(value); }

    bool has(const std::string& key) const { return slots_.count(key) != 0; }

    // 不关心类型时用：键不存在时返回 nullptr。流程用它检查端口类型，oi_cli 用它打印结果。
    const Value* find(const std::string& key) const {
        auto it = slots_.find(key);
        return it == slots_.end() ? nullptr : &it->second;
    }

    // 键不存在或存放的是其它类型时返回 nullptr。
    template <typename T>
    const T* get(const std::string& key) const {
        auto it = slots_.find(key);
        if (it == slots_.end()) return nullptr;
        return std::get_if<T>(&it->second);
    }

    void clear() { slots_.clear(); }
    std::size_t size() const { return slots_.size(); }

private:
    std::map<std::string, Value> slots_;
};

}  // namespace oi
