// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// TensorRT for RTX 的头文件要包含
// cuda_runtime_api.h，但是只用到里面两个句柄类型，而且都是不透明的指针。CUDA 开发包不开源，
// 编译机上也不用装，所以这里自己声明这两个类型。只给 trt_runtime.cpp 用；显卡驱动的接口在
// cuda_driver.h。
#pragma once

struct CUstream_st;
struct CUevent_st;
using cudaStream_t = CUstream_st*;
using cudaEvent_t = CUevent_st*;
