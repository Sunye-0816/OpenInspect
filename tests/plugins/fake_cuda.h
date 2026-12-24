// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 假的显卡驱动 oi_fake_cuda 和测试程序共用：测试程序设好它该怎么做，再看插件怎么调的。
#pragma once

struct FakeCuda {
    // 该怎么做
    int version = 12090;
    int device_count = 1;
    int architecture = 89;
    // 名字是 fail_function 的函数返回 fail_code。
    const char* fail_function = "";
    int fail_code = 0;
    // 记下来的
    int contexts = 0;         // 主上下文被拿了几次、还没放
    int pushed = 0;           // 当前线程里压着几层上下文
    int streams = 0;          // 还没删的队列
    int allocations = 0;      // 还没放的显存、内存块
    int without_context = 0;  // 没有当前上下文就调用了要它的函数
};

// oi_fake_cuda 导出的函数，返回它里面的那一份。
using FakeCudaStateFn = FakeCuda* (*)();
constexpr char kFakeCudaStateSymbol[] = "fakeCudaState";
