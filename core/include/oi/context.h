// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <map>
#include <string>

#include "oi/types.h"

namespace oi {

// Key-value store shared by all operators during one inspection run.
// Upstream operators write their output ports, downstream operators read them.
// Keys are "<node_id>.<port>", e.g. "locate.pose".
class Context {
public:
    void set(const std::string& key, Value value) { slots_[key] = std::move(value); }

    bool has(const std::string& key) const { return slots_.count(key) != 0; }

    // Returns nullptr when the key is missing or holds another type.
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
