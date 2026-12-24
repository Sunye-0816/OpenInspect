// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 假的显卡驱动：导出 infer.tensorrt 用到的那些 CUDA 函数，“显存”就是内存。拷贝和真的一样是排队的，
// 等到 cuStreamSynchronize 才做，忘了等就读不到结果。
#include "fake_cuda.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <vector>

#include "oi/plugin_api.h"

#define FAKE_CUDA(name) OI_PLUGIN_EXPORT int name
// 测试要它出错时就出错。
#define MAY_FAIL(name) \
    if (std::strcmp(g_state.fail_function, name) == 0) return g_state.fail_code
#define NEEDS_CONTEXT() \
    if (g_state.pushed == 0) ++g_state.without_context

namespace {

FakeCuda g_state;
std::vector<std::function<void()>> g_queue;
int g_context = 0, g_stream = 0;

void* toPointer(unsigned long long ptr) {
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(ptr));
}

}  // namespace

OI_PLUGIN_EXPORT FakeCuda* fakeCudaState() { return &g_state; }

FAKE_CUDA(cuInit)(unsigned) {
    MAY_FAIL("cuInit");
    return 0;
}
FAKE_CUDA(cuDriverGetVersion)(int* version) {
    *version = g_state.version;
    return 0;
}
FAKE_CUDA(cuGetErrorName)(int error, const char** name) {
    *name = error == 2 ? "CUDA_ERROR_OUT_OF_MEMORY" : "CUDA_ERROR_SOMETHING";
    return 0;
}
FAKE_CUDA(cuGetErrorString)(int, const char** text) {
    *text = "what happened";
    return 0;
}
FAKE_CUDA(cuDeviceGetCount)(int* count) {
    MAY_FAIL("cuDeviceGetCount");
    *count = g_state.device_count;
    return 0;
}
FAKE_CUDA(cuDeviceGet)(int* device, int ordinal) {
    if (ordinal >= g_state.device_count) return 101;
    *device = ordinal + 10;  // 句柄和编号不是一回事
    return 0;
}
FAKE_CUDA(cuDeviceGetName)(char* name, int size, int device) {
    const char text[] = "Fake RTX ";
    if (size < 11 || device < 10) return 1;
    std::memcpy(name, text, sizeof(text));
    name[9] = static_cast<char>('0' + device - 10);
    name[10] = '\0';
    return 0;
}
FAKE_CUDA(cuDeviceGetAttribute)(int* value, int attribute, int) {
    if (attribute != 75 && attribute != 76) return 1;
    *value = attribute == 75 ? g_state.architecture / 10 : g_state.architecture % 10;
    return 0;
}
FAKE_CUDA(cuDevicePrimaryCtxRetain)(void** context, int) {
    MAY_FAIL("cuDevicePrimaryCtxRetain");
    ++g_state.contexts;
    *context = &g_context;
    return 0;
}
FAKE_CUDA(cuDevicePrimaryCtxRelease_v2)(int) {
    --g_state.contexts;
    return 0;
}
FAKE_CUDA(cuCtxPushCurrent_v2)(void* context) {
    MAY_FAIL("cuCtxPushCurrent");
    if (context != &g_context) return 201;
    ++g_state.pushed;
    return 0;
}
FAKE_CUDA(cuCtxPopCurrent_v2)(void** context) {
    *context = &g_context;
    --g_state.pushed;
    return 0;
}
FAKE_CUDA(cuStreamCreate)(void** stream, unsigned) {
    NEEDS_CONTEXT();
    MAY_FAIL("cuStreamCreate");
    ++g_state.streams;
    *stream = &g_stream;
    return 0;
}
FAKE_CUDA(cuStreamDestroy_v2)(void*) {
    NEEDS_CONTEXT();
    --g_state.streams;
    return 0;
}
FAKE_CUDA(cuStreamSynchronize)(void*) {
    NEEDS_CONTEXT();
    for (const auto& work : g_queue) work();
    g_queue.clear();
    MAY_FAIL("cuStreamSynchronize");
    return 0;
}
FAKE_CUDA(cuMemAlloc_v2)(unsigned long long* ptr, std::size_t bytes) {
    NEEDS_CONTEXT();
    MAY_FAIL("cuMemAlloc");
    ++g_state.allocations;
    *ptr = reinterpret_cast<std::uintptr_t>(std::malloc(bytes));
    return 0;
}
FAKE_CUDA(cuMemFree_v2)(unsigned long long ptr) {
    NEEDS_CONTEXT();
    --g_state.allocations;
    std::free(toPointer(ptr));
    return 0;
}
FAKE_CUDA(cuMemAllocHost_v2)(void** ptr, std::size_t bytes) {
    NEEDS_CONTEXT();
    MAY_FAIL("cuMemAllocHost");
    ++g_state.allocations;
    *ptr = std::malloc(bytes);
    return 0;
}
FAKE_CUDA(cuMemFreeHost)(void* ptr) {
    NEEDS_CONTEXT();
    --g_state.allocations;
    std::free(ptr);
    return 0;
}
FAKE_CUDA(cuMemcpyHtoDAsync_v2)
(unsigned long long dst, const void* src, std::size_t bytes, void*) {
    NEEDS_CONTEXT();
    g_queue.push_back([=] { std::memcpy(toPointer(dst), src, bytes); });
    return 0;
}
FAKE_CUDA(cuMemcpyDtoHAsync_v2)(void* dst, unsigned long long src, std::size_t bytes, void*) {
    NEEDS_CONTEXT();
    g_queue.push_back([=] { std::memcpy(dst, toPointer(src), bytes); });
    return 0;
}
