// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 故意触发各编译器警告的源文件，模拟 third_party/ 里的第三方代码（例如 shape_based_matching
// 里没开 OpenMP 时的 #pragma omp、有符号与无符号比较、未使用的变量、多余的分号）。
// 用 oi_add_third_party_library 编译时这些警告都应被关闭，不能因为警告即错误而失败。
#include "noisy.h"

#include <vector>

int noisySum(const int* values, int count) {
    std::vector<int> copy(values, values + count);
    int sum = 0;
    int unused_local = 42;
    double scale = 1.0;
#pragma omp parallel for reduction(+ : sum)
    for (int i = 0; i < copy.size(); ++i) {
        sum += copy[i] * scale;
    }
    return sum;
};
