// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 故意写得“不干净”的头文件，模拟 third_party/ 里的第三方代码：
// 内联函数里有未使用的参数。它通过 oi_add_third_party_library 以系统头文件方式导出，
// 所以按本项目的严格警告编译的代码包含它时不应报错。
#pragma once

inline int noisyInlineHelper(int value, int unused_flag) { return value + 1; }

int noisySum(const int* values, int count);
