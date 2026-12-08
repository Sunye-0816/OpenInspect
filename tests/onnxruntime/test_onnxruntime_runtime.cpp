// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 按推理后端插件的做法加载 ONNX Runtime 官方包：先设置 ORT_DISABLE_TELEMETRY=1 关掉遥测，
// 再按完整路径加载 onnxruntime/ 目录里的动态库，检查版本，并且能创建、释放 OrtEnv。
// 退出码 = 失败的检查数。
#include <onnxruntime_c_api.h>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>

#include "oi/platform.h"

namespace fs = std::filesystem;

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

// OrtStatus 转成 bool；失败时打印错误信息并释放。
bool ortOk(const OrtApi* api, OrtStatus* status) {
    if (status == nullptr) return true;
    std::cerr << "ONNX Runtime error: " << api->GetErrorMessage(status) << "\n";
    api->ReleaseStatus(status);
    return false;
}

void testLoadRuntime() {
    // 必须在加载 ONNX Runtime 之前设置。
    CHECK(oi::setEnvironmentVariable("ORT_DISABLE_TELEMETRY", "1").ok());
    const char* flag = std::getenv("ORT_DISABLE_TELEMETRY");
    CHECK(flag != nullptr && std::string(flag) == "1");

    // 动态库和要随它分发的许可证文件都复制到了 onnxruntime/ 目录。
    const fs::path dir = fs::u8path(OI_TEST_ONNXRUNTIME_DIR);
    const fs::path library = dir / OI_ONNXRUNTIME_LIBRARY_NAME;
    for (const char* name : {"LICENSE", "ThirdPartyNotices.txt", "Privacy.md"}) {
        CHECK(fs::exists(dir / name));
    }

    void* handle = nullptr;
    const oi::Status st = oi::loadLibrary(library.u8string(), &handle);
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(st.ok() && handle != nullptr);
    if (handle == nullptr) return;

    void* symbol = oi::findSymbol(handle, "OrtGetApiBase");
    CHECK(symbol != nullptr);
    if (symbol == nullptr) return;
    // 用的是 onnxruntime/ 目录里这一份，不是系统路径里的同名库。
    std::error_code ec;
    CHECK(fs::equivalent(fs::u8path(oi::modulePath(symbol)), library, ec) && !ec);

    using GetApiBaseFn = const OrtApiBase*(ORT_API_CALL*)();
    const OrtApiBase* base = reinterpret_cast<GetApiBaseFn>(symbol)();
    CHECK(base != nullptr);
    if (base == nullptr) return;
    CHECK(std::string(base->GetVersionString()) == OI_ONNXRUNTIME_VERSION);
    const OrtApi* api = base->GetApi(ORT_API_VERSION);
    CHECK(api != nullptr);
    if (api == nullptr) return;

    OrtEnv* env = nullptr;
    CHECK(ortOk(api,
                api->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "oi_onnxruntime_runtime_tests", &env)));
    CHECK(env != nullptr);

    char** providers = nullptr;
    int count = 0;
    CHECK(ortOk(api, api->GetAvailableProviders(&providers, &count)));
    bool has_cpu = false;
    for (int i = 0; i < count; ++i) {
        if (std::string(providers[i]) == "CPUExecutionProvider") has_cpu = true;
    }
    CHECK(has_cpu);
    if (providers != nullptr) CHECK(ortOk(api, api->ReleaseAvailableProviders(providers, count)));
    if (env != nullptr) api->ReleaseEnv(env);
}

}  // namespace

int main() {
    testLoadRuntime();
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
