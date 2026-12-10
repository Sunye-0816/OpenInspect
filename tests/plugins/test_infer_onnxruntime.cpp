// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// infer.onnxruntime 推理后端插件测试：运行时拼装 ONNX protobuf 字节写入中文临时目录，
// 检查插件注册、加载前关闭遥测、动态维度与整型/布尔类型转换、输出缓冲区复用以及错误处理。
// 退出码 = 失败的检查数。
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "../common/onnx_test_models.h"
#include "oi/inference.h"
#include "oi/plugin_loader.h"

namespace fs = std::filesystem;

namespace {

using oi::test_onnx::buildBoolIdentityModel;
using oi::test_onnx::buildCastInt64Model;
using oi::test_onnx::buildFloat16Model;
using oi::test_onnx::buildMul2Model;
using oi::test_onnx::Bytes;
using oi::test_onnx::writeBytes;

int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

bool near(float a, float b, float tol = 1e-5f) { return std::fabs(a - b) <= tol; }

// ---------- 测试用例 ----------

void testRegistrationAndTelemetry(const oi::Registry& reg, bool telemetry_initially_unset) {
    // 工厂函数不能在注册阶段提前加载 ONNX Runtime。
    if (telemetry_initially_unset) {
        CHECK(std::getenv("ORT_DISABLE_TELEMETRY") == nullptr);
    }

    // 确认插件旁边的 onnxruntime/ 目录带有许可证和隐私文件。
    const fs::path ort_dir =
        fs::u8path(OI_INFER_ONNXRUNTIME_PLUGIN_PATH).parent_path() / "onnxruntime";
    for (const char* name : {"LICENSE", "ThirdPartyNotices.txt", "Privacy.md"}) {
        CHECK(fs::exists(ort_dir / name));
    }

    const auto backends = reg.listBackends();
    CHECK(backends.size() == 1);
    if (!backends.empty()) {
        CHECK(backends[0].name == "infer.onnxruntime");
        CHECK(backends[0].version == "0.1.0");
        CHECK(backends[0].priority == 100);
        CHECK(backends[0].license ==
              "MIT AND Apache-2.0 AND BSD-2-Clause AND BSD-3-Clause AND BSL-1.0 AND MPL-2.0 AND "
              "Zlib AND curl AND blessing");
    }

    std::unique_ptr<oi::IInferenceBackend> backend;
    const oi::Status st = reg.createBackend("auto", &backend);
    if (!st.ok()) std::cerr << "createBackend(auto) failed: " << st.message() << "\n";
    CHECK(st.ok());
    CHECK(backend != nullptr);
    if (!backend) return;

    CHECK(backend->info().name == "infer.onnxruntime");
    CHECK(backend->available());
    CHECK(backend->inputs().empty());
    CHECK(backend->outputs().empty());

    const char* flag = std::getenv("ORT_DISABLE_TELEMETRY");
    CHECK(flag != nullptr && std::string(flag) == "1");
}

void testMulModel(const oi::Registry& reg, const std::string& model_path) {
    std::unique_ptr<oi::IInferenceBackend> backend;
    CHECK(reg.createBackend("infer.onnxruntime", &backend).ok());
    if (!backend) return;

    // load() 之前调用 infer() 返回 kFailedPrecondition。
    std::vector<oi::Tensor> outputs;
    CHECK(backend->infer({}, &outputs).code() == oi::StatusCode::kFailedPrecondition);

    oi::ModelSpec spec;
    spec.onnx_path = model_path;
    const oi::Status load_st = backend->load(spec);
    if (!load_st.ok()) std::cerr << "load(mul2) failed: " << load_st.message() << "\n";
    CHECK(load_st.ok());
    if (!load_st.ok()) return;

    // 第二次调用 load() 返回 kFailedPrecondition。
    CHECK(backend->load(spec).code() == oi::StatusCode::kFailedPrecondition);

    const auto ins = backend->inputs();
    const auto outs = backend->outputs();
    CHECK(ins.size() == 1 && ins[0].name == "x" &&
          (ins[0].shape == std::vector<std::int64_t>{-1, 3}));
    CHECK(outs.size() == 1 && outs[0].name == "y" &&
          (outs[0].shape == std::vector<std::int64_t>{-1, 3}));

    // N = 1（同时测试输入 name 留空允许通过）。
    oi::Tensor in1{"", {1, 3}, {1.5f, -2.0f, 4.25f}};
    oi::Status st = backend->infer({in1}, &outputs);
    if (!st.ok()) std::cerr << "infer(N=1) failed: " << st.message() << "\n";
    CHECK(st.ok());
    CHECK(outputs.size() == 1);
    if (outputs.size() == 1) {
        CHECK(outputs[0].name == "y");
        CHECK((outputs[0].shape == std::vector<std::int64_t>{1, 3}));
        CHECK(outputs[0].data.size() == 3);
        if (outputs[0].data.size() == 3) {
            CHECK(near(outputs[0].data[0], 3.0f));
            CHECK(near(outputs[0].data[1], -4.0f));
            CHECK(near(outputs[0].data[2], 8.5f));
        }
    }

    // N = 2 连续推理两次，第二次 outputs[0].data.data() 指针不变。
    oi::Tensor in2{"x", {2, 3}, {1.0f, 2.0f, 3.0f, -4.0f, 0.0f, 0.5f}};
    st = backend->infer({in2}, &outputs);
    CHECK(st.ok());
    CHECK(outputs.size() == 1 && outputs[0].data.size() == 6);
    const float* first_ptr = outputs.empty() ? nullptr : outputs[0].data.data();
    CHECK(first_ptr != nullptr);
    if (outputs.size() == 1 && outputs[0].data.size() == 6) {
        CHECK((outputs[0].shape == std::vector<std::int64_t>{2, 3}));
        CHECK(near(outputs[0].data[0], 2.0f) && near(outputs[0].data[3], -8.0f) &&
              near(outputs[0].data[5], 1.0f));
    }

    oi::Tensor in2_again{"x", {2, 3}, {-1.0f, 0.25f, 5.0f, 2.0f, -3.0f, 1.5f}};
    st = backend->infer({in2_again}, &outputs);
    CHECK(st.ok());
    CHECK(outputs.size() == 1 && outputs[0].data.data() == first_ptr);
    if (outputs.size() == 1 && outputs[0].data.size() == 6) {
        CHECK(near(outputs[0].data[0], -2.0f) && near(outputs[0].data[1], 0.5f) &&
              near(outputs[0].data[2], 10.0f) && near(outputs[0].data[5], 3.0f));
    }

    // infer() 参数错误检查。
    CHECK(backend->infer({in1}, nullptr).code() == oi::StatusCode::kInvalidArgument);
    CHECK(backend->infer({}, &outputs).code() == oi::StatusCode::kInvalidArgument);
    CHECK(backend->infer({in1, in1}, &outputs).code() == oi::StatusCode::kInvalidArgument);
    CHECK(backend->infer({oi::Tensor{"wrong", {1, 3}, {1.0f, 2.0f, 3.0f}}}, &outputs).code() ==
          oi::StatusCode::kInvalidArgument);
    CHECK(backend->infer({oi::Tensor{"x", {2, 3}, {1.0f, 2.0f, 3.0f, 4.0f, 5.0f}}}, &outputs)
              .code() == oi::StatusCode::kInvalidArgument);
    CHECK(backend->infer({oi::Tensor{"x", {1, 4}, {1.0f, 2.0f, 3.0f, 4.0f}}}, &outputs).code() ==
          oi::StatusCode::kInvalidArgument);
    CHECK(backend->infer({oi::Tensor{"x", {3}, {1.0f, 2.0f, 3.0f}}}, &outputs).code() ==
          oi::StatusCode::kInvalidArgument);
    CHECK(backend->infer({oi::Tensor{"x", {-1, 3}, {1.0f, 2.0f, 3.0f}}}, &outputs).code() ==
          oi::StatusCode::kInvalidArgument);
}

void testCastAndBoolModels(const oi::Registry& reg, const std::string& cast_path,
                           const std::string& bool_path) {
    std::unique_ptr<oi::IInferenceBackend> backend;
    CHECK(reg.createBackend("infer.onnxruntime", &backend).ok());
    if (!backend) return;

    oi::ModelSpec spec;
    spec.onnx_path = cast_path;
    const oi::Status load_st = backend->load(spec);
    if (!load_st.ok()) std::cerr << "load(cast) failed: " << load_st.message() << "\n";
    CHECK(load_st.ok());
    if (!load_st.ok()) return;

    std::vector<oi::Tensor> outputs;
    oi::Status st = backend->infer({oi::Tensor{"n", {2}, {3.0f, -2.0f}}}, &outputs);
    CHECK(st.ok());
    CHECK(outputs.size() == 1 && outputs[0].name == "m" && outputs[0].data.size() == 2);
    if (outputs.size() == 1 && outputs[0].data.size() == 2) {
        CHECK(near(outputs[0].data[0], 3.0f));
        CHECK(near(outputs[0].data[1], -2.0f));
    }

    // 整型输入先四舍五入再转换；非有限浮点值报错。
    st = backend->infer({oi::Tensor{"n", {2}, {2.6f, -2.6f}}}, &outputs);
    CHECK(st.ok());
    if (outputs.size() == 1 && outputs[0].data.size() == 2) {
        CHECK(near(outputs[0].data[0], 3.0f));
        CHECK(near(outputs[0].data[1], -3.0f));
    }
    const float nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(backend->infer({oi::Tensor{"n", {2}, {nan, 1.0f}}}, &outputs).code() ==
          oi::StatusCode::kInvalidArgument);

    // bool 输入与输出。
    std::unique_ptr<oi::IInferenceBackend> bool_backend;
    CHECK(reg.createBackend("infer.onnxruntime", &bool_backend).ok());
    if (!bool_backend) return;
    oi::ModelSpec bool_spec;
    bool_spec.onnx_path = bool_path;
    CHECK(bool_backend->load(bool_spec).ok());
    st = bool_backend->infer({oi::Tensor{"flag", {3}, {0.0f, -2.5f, 3.0f}}}, &outputs);
    CHECK(st.ok());
    CHECK(outputs.size() == 1 && outputs[0].data.size() == 3);
    if (outputs.size() == 1 && outputs[0].data.size() == 3) {
        CHECK(outputs[0].data[0] == 0.0f && outputs[0].data[1] == 1.0f &&
              outputs[0].data[2] == 1.0f);
    }
}

void testLoadErrorsAndOptions(const oi::Registry& reg, const fs::path& dir,
                              const std::string& mul_path, const std::string& broken_path,
                              const std::string& f16_path) {
    auto tryLoad = [&reg](const oi::ModelSpec& spec) -> oi::Status {
        std::unique_ptr<oi::IInferenceBackend> backend;
        oi::Status st = reg.createBackend("infer.onnxruntime", &backend);
        if (!st.ok()) return st;
        return backend->load(spec);
    };

    // 文件不存在返回 kNotFound。
    {
        oi::ModelSpec spec;
        spec.onnx_path = (dir / fs::u8path("不存在的模型.onnx")).u8string();
        CHECK(tryLoad(spec).code() == oi::StatusCode::kNotFound);
    }
    // 坏模型字节返回 kInvalidArgument。
    {
        oi::ModelSpec spec;
        spec.onnx_path = broken_path;
        CHECK(tryLoad(spec).code() == oi::StatusCode::kInvalidArgument);
    }
    // precision / device / 选项校验。
    {
        oi::ModelSpec spec;
        spec.onnx_path = mul_path;
        spec.precision = "fp16";
        CHECK(tryLoad(spec).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        oi::ModelSpec spec;
        spec.onnx_path = mul_path;
        spec.device = "cuda:0";
        CHECK(tryLoad(spec).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        oi::ModelSpec spec;
        spec.onnx_path = mul_path;
        spec.options["onnxruntime.nope"] = "1";
        CHECK(tryLoad(spec).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        oi::ModelSpec spec;
        spec.onnx_path = mul_path;
        spec.options["onnxruntime.intra_op_threads"] = "abc";
        CHECK(tryLoad(spec).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        oi::ModelSpec spec;
        spec.onnx_path = mul_path;
        spec.options["onnxruntime.intra_op_threads"] = "-1";
        CHECK(tryLoad(spec).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        oi::ModelSpec spec;
        spec.onnx_path = mul_path;
        spec.options["onnxruntime.graph_optimization"] = "turbo";
        CHECK(tryLoad(spec).code() == oi::StatusCode::kInvalidArgument);
    }
    // 模型含不支持的 float16 元素类型，返回 kInvalidArgument 且消息写明张量名。
    {
        oi::ModelSpec spec;
        spec.onnx_path = f16_path;
        const oi::Status st = tryLoad(spec);
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
        CHECK(contains(st.message(), "half_in"));
    }
    // 其它后端前缀的选项被忽略，合法的 onnxruntime 选项可以正常加载。
    {
        oi::ModelSpec spec;
        spec.onnx_path = mul_path;
        spec.device = "cpu";
        spec.options["tensorrt.cache_dir"] = "/tmp/trt_cache";
        spec.options["onnxruntime.intra_op_threads"] = "2";
        spec.options["onnxruntime.graph_optimization"] = "basic";
        const oi::Status st = tryLoad(spec);
        if (!st.ok()) std::cerr << "load(with options) failed: " << st.message() << "\n";
        CHECK(st.ok());
    }
}

}  // namespace

int main() {
    const bool telemetry_initially_unset = (std::getenv("ORT_DISABLE_TELEMETRY") == nullptr);

    oi::Registry reg;
    oi::PluginLoader loader;
    const oi::Status load_st = loader.load(OI_INFER_ONNXRUNTIME_PLUGIN_PATH, reg);
    if (!load_st.ok()) std::cerr << "failed to load plugin: " << load_st.message() << "\n";
    CHECK(load_st.ok());
    if (!load_st.ok()) return g_failures;

    testRegistrationAndTelemetry(reg, telemetry_initially_unset);

    const fs::path dir = fs::temp_directory_path() / fs::u8path("oi_推理后端测试");
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);

    const std::string mul_path = writeBytes(dir, "乘法模型.onnx", buildMul2Model());
    const std::string cast_path = writeBytes(dir, "类型转换.onnx", buildCastInt64Model());
    const std::string bool_path = writeBytes(dir, "布尔模型.onnx", buildBoolIdentityModel());
    const std::string f16_path = writeBytes(dir, "半精度.onnx", buildFloat16Model());
    const Bytes garbage = {'n', 'o', 't', '-', 'o', 'n', 'n', 'x'};
    const std::string broken_path = writeBytes(dir, "坏模型.onnx", garbage);

    testMulModel(reg, mul_path);
    testCastAndBoolModels(reg, cast_path, bool_path);
    testLoadErrorsAndOptions(reg, dir, mul_path, broken_path, f16_path);

    fs::remove_all(dir, ec);

    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
