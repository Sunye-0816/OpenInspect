// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// infer.tensorrt 怎么用显卡驱动自带的接口：找驱动、找显卡、分配和释放、拷贝。用假的驱动
// （fake_cuda.cpp），不需要 NVIDIA 显卡。退出码 = 失败的检查数。
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cuda_driver.h"
#include "fake_cuda.h"
#include "oi/platform.h"

namespace trt = oi::tensorrt;
using namespace oi::infer_tensorrt;
using oi::Status;
using oi::StatusCode;

namespace {

int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

FakeCuda* g_fake = nullptr;

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

Status openFake(std::shared_ptr<CudaDriver>* driver, std::string* reason) {
    return CudaDriver::open({"/no/such/libcuda.so", OI_FAKE_CUDA_PATH}, driver, reason);
}

// 全都放掉了、没有忘了切到显卡的上下文。
void checkNothingLeft() {
    CHECK(g_fake->contexts == 0);
    CHECK(g_fake->pushed == 0);
    CHECK(g_fake->streams == 0);
    CHECK(g_fake->allocations == 0);
    CHECK(g_fake->without_context == 0);
}

void testOpen() {
    std::shared_ptr<CudaDriver> driver;
    std::string reason;
    // 没装驱动
    CHECK(CudaDriver::open({"/no/such/libcuda.so"}, &driver, &reason).code() ==
          StatusCode::kUnavailable);
    CHECK(reason == trt::kGpuNotAccessible && driver == nullptr);
    CHECK(!CudaDriver::systemLibraries().empty());
    // 是别的动态库：当作驱动太旧，缺函数
    Status st = CudaDriver::open({OI_TEST_PLUGIN_PATH}, &driver, &reason);
    CHECK(reason == trt::kDriverTooOld && contains(st.message(), "cuInit"));

    *g_fake = {};
    g_fake->fail_function = "cuInit";
    g_fake->fail_code = 100;
    st = openFake(&driver, &reason);
    CHECK(reason == trt::kGpuNotAccessible && contains(st.message(), "what happened"));

    *g_fake = {};
    g_fake->version = 12080;
    st = openFake(&driver, &reason);
    CHECK(reason == trt::kDriverTooOld && contains(st.message(), "CUDA 12.8,"));
    CHECK(driver == nullptr);

    // 显卡太旧不算失败
    *g_fake = {};
    g_fake->version = 13010;
    g_fake->device_count = 2;
    g_fake->architecture = 61;
    CHECK(openFake(&driver, &reason).ok() && reason.empty());
    CHECK(driver->version() == "13.1");
    CHECK(driver->devices().size() == 2);
    CHECK(driver->devices()[1].index == 1 && driver->devices()[1].name == "Fake RTX 1");
    CHECK(driver->devices()[1].architecture == 61 && !driver->devices()[1].supported);

    *g_fake = {};
    for (const auto& [architecture, supported] :
         {std::pair{75, true}, std::pair{80, false}, std::pair{86, true}, std::pair{120, true}}) {
        g_fake->architecture = architecture;
        CHECK(openFake(&driver, &reason).ok());
        CHECK(driver->devices().size() == 1 && driver->devices()[0].supported == supported);
    }

    *g_fake = {};
    g_fake->fail_function = "cuDeviceGetCount";
    g_fake->fail_code = 100;
    CHECK(openFake(&driver, &reason).ok() && driver->devices().empty());
}

void testSession() {
    *g_fake = {};
    std::shared_ptr<CudaDriver> driver;
    std::string reason;
    CHECK(openFake(&driver, &reason).ok());
    std::unique_ptr<CudaSession> session;
    CHECK(!CudaSession::create(driver, 3, &session).ok() && session == nullptr);
    CHECK(CudaSession::create(driver, 0, &session).ok());
    CHECK(g_fake->pushed == 0 && session->stream() != nullptr);
    {
        const CudaSession::Current current(*session);
        CHECK(current.status().ok() && g_fake->pushed == 1);
        CHECK(session->addBuffer(4).ok() && session->addBuffer(8).ok());
        CHECK(session->device(0) != nullptr && session->device(0) != session->host(0));
        // 送到显存，再改掉内存里的，读回来的还是原来的
        std::memcpy(session->host(0), "abcd", 4);
        CHECK(session->upload(0).ok() && session->synchronize().ok());
        CHECK(std::memcmp(session->device(0), "abcd", 4) == 0);
        std::memcpy(session->host(0), "----", 4);
        CHECK(session->download(0).ok() && session->synchronize().ok());
        CHECK(std::memcmp(session->host(0), "abcd", 4) == 0);
        // 跑到一半显卡出错
        g_fake->fail_function = "cuStreamSynchronize";
        g_fake->fail_code = 999;
        const Status st = session->synchronize();
        CHECK(st.code() == StatusCode::kUnavailable && contains(st.message(), "(999)"));
        CHECK(st.message().rfind(trt::kOutOfMemoryPrefix, 0) != 0);
    }
    CHECK(g_fake->pushed == 0 && g_fake->allocations == 4);
    session.reset();
    checkNothingLeft();
}

void testFailures() {
    std::shared_ptr<CudaDriver> driver;
    std::string reason;
    *g_fake = {};
    CHECK(openFake(&driver, &reason).ok());
    for (const char* function :
         {"cuDevicePrimaryCtxRetain", "cuCtxPushCurrent", "cuStreamCreate"}) {
        *g_fake = {};
        g_fake->fail_function = function;
        g_fake->fail_code = 1;
        std::unique_ptr<CudaSession> session;
        CHECK(contains(CudaSession::create(driver, 0, &session).message(), function));
        CHECK(session == nullptr);
        g_fake->without_context = 0;  // 切不到显卡时照样试着释放，不算错
        checkNothingLeft();
    }
    // 显存不够、固定不住内存
    for (const char* function : {"cuMemAlloc", "cuMemAllocHost"}) {
        *g_fake = {};
        std::unique_ptr<CudaSession> session;
        CHECK(CudaSession::create(driver, 0, &session).ok());
        {
            const CudaSession::Current current(*session);
            CHECK(session->addBuffer(16).ok());
            g_fake->fail_function = function;
            g_fake->fail_code = 2;
            const Status st = session->addBuffer(16);
            CHECK(st.message().rfind(trt::kOutOfMemoryPrefix, 0) == 0);
            CHECK(g_fake->allocations == 2);
        }
        session.reset();
        checkNothingLeft();
    }
}

}  // namespace

int main() {
    void* library = nullptr;
    const Status st = oi::loadLibrary(OI_FAKE_CUDA_PATH, &library);
    const auto state =
        reinterpret_cast<FakeCudaStateFn>(oi::findSymbol(library, kFakeCudaStateSymbol));
    if (state == nullptr) {
        std::cerr << "cannot load the fake driver: " << st.message() << "\n";
        return 1;
    }
    g_fake = state();
    testOpen();
    testSession();
    testFailures();
    if (g_failures == 0) std::cout << "all CUDA driver tests passed\n";
    return g_failures;
}
