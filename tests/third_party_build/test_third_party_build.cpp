// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检查 cmake/OiThirdParty.cmake：第三方代码关闭警告编译、头文件作为系统头文件导出。
// 能编译通过本身就是主要的检查（预设开了警告即错误），运行时再确认函数结果正确。
#include <iostream>

#include "noisy.h"

int main() {
    const int values[] = {1, 2, 3, 4};
    int failures = 0;
    if (noisySum(values, 4) != 10) {
        std::cerr << "noisySum returned a wrong value\n";
        ++failures;
    }
    if (noisyInlineHelper(1, 0) != 2) {
        std::cerr << "noisyInlineHelper returned a wrong value\n";
        ++failures;
    }
    std::cout << (failures == 0 ? "third-party build: all tests passed" : "FAILED") << "\n";
    return failures;
}
