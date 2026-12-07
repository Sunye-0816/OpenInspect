// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "oi/operator.h"

namespace oi {

// 保存本进程已知的全部算子类型。插件在入口函数里向它注册。
class Registry {
public:
    // 拒绝重名的算子，以及声明的许可证不符合许可证策略的算子。
    Status add(OperatorFactory factory);

    std::unique_ptr<IOperator> create(const std::string& name) const;
    std::vector<OperatorInfo> list() const;

private:
    struct Entry {
        OperatorInfo info;
        OperatorFactory factory;
    };
    std::map<std::string, Entry> entries_;
};

}  // namespace oi
