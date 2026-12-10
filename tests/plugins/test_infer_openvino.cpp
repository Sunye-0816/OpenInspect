// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// infer.openvino 推理后端插件测试：运行时拼装 ONNX protobuf 字节写入带随机后缀的中文临时目录，
// 检查插件注册、与 infer.onnxruntime 共存时的优先级、动态维度、整型/布尔转换、输出缓冲区复用、
// 编译后 INFERENCE_PRECISION_HINT=f32、模型缓存目录、设备/精度/选项与推理错误处理。
// 退出码 = 失败的检查数。
#include <cmath>
#include <cstdint>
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
#include "openvino_backend.h"

namespace fs = std::filesystem;

namespace {

using oi::test_onnx::buildBoolIdentityModel;
using oi::test_onnx::buildCastInt64Model;
using oi::test_onnx::buildFloat16Model;
using oi::test_onnx::buildMul2Model;
using oi::test_onnx::Bytes;
using oi::test_onnx::makeUniqueTempDir;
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

void testRegistrationAndRuntimeFiles(const oi::Registry& reg) {
    // 确认插件旁边的 openvino/ 目录带有 C 运行库和全部四个许可证文件。
    const fs::path ov_dir = fs::u8path(OI_INFER_OPENVINO_PLUGIN_PATH).parent_path() / "openvino";
    for (const char* name :
         {OI_OPENVINO_C_LIBRARY_NAME, "LICENSE", "runtime-third-party-programs.txt",
          "onednn_third-party-programs.txt", "onetbb_third-party-programs.txt"}) {
        CHECK(fs::exists(ov_dir / name));
    }

    const auto backends = reg.listBackends();
    CHECK(backends.size() == 1);
    if (!backends.empty()) {
        CHECK(backends[0].name == "infer.openvino");
        CHECK(backends[0].version == "0.1.0");
        CHECK(backends[0].priority == 200);
        CHECK(backends[0].license == "Apache-2.0 AND MIT AND BSD-3-Clause AND BSL-1.0 AND Zlib");
    }

    std::unique_ptr<oi::IInferenceBackend> backend;
    const oi::Status st = reg.createBackend("auto", &backend);
    if (!st.ok()) std::cerr << "createBackend(auto) failed: " << st.message() << "\n";
    CHECK(st.ok());
    CHECK(backend != nullptr);
    if (!backend) return;

    CHECK(backend->info().name == "infer.openvino");
    CHECK(backend->available());
    CHECK(backend->inputs().empty());
    CHECK(backend->outputs().empty());
}

#if defined(OI_INFER_ONNXRUNTIME_PLUGIN_PATH)
void testPriorityOverOnnxRuntime() {
    // 无论先加载哪一个推理插件，createBackend("auto") 都应选中优先级 200 的 infer.openvino。
    oi::PluginLoader loader;
    for (int order = 0; order < 2; ++order) {
        oi::Registry reg;
        const char* first =
            order == 0 ? OI_INFER_ONNXRUNTIME_PLUGIN_PATH : OI_INFER_OPENVINO_PLUGIN_PATH;
        const char* second =
            order == 0 ? OI_INFER_OPENVINO_PLUGIN_PATH : OI_INFER_ONNXRUNTIME_PLUGIN_PATH;
        CHECK(loader.load(first, reg).ok());
        CHECK(loader.load(second, reg).ok());
        CHECK(reg.listBackends().size() == 2);

        std::unique_ptr<oi::IInferenceBackend> auto_backend;
        const oi::Status st = reg.createBackend("auto", &auto_backend);
        if (!st.ok())
            std::cerr << "createBackend(auto) both loaded failed: " << st.message() << "\n";
        CHECK(st.ok() && auto_backend != nullptr);
        if (auto_backend) {
            CHECK(auto_backend->info().name == "infer.openvino");
        }
    }
}
#endif

void testMulModel(const oi::Registry& reg, const std::string& model_path) {
    std::unique_ptr<oi::IInferenceBackend> backend;
    CHECK(reg.createBackend("infer.openvino", &backend).ok());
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
    CHECK(reg.createBackend("infer.openvino", &backend).ok());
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
    CHECK(reg.createBackend("infer.openvino", &bool_backend).ok());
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

void testPrecisionHints(const std::string& mul_path) {
    // precision 为 "fp32" 时，必须显式设置 INFERENCE_PRECISION_HINT=f32，
    // 通过 ov_compiled_model_get_property 从已编译模型上读回来核对。
    const fs::path ov_dir = fs::u8path(OI_INFER_OPENVINO_PLUGIN_PATH).parent_path() / "openvino";
    {
        oi::infer_openvino::OpenVinoBackend backend(ov_dir.u8string());

        oi::ModelSpec spec;
        spec.onnx_path = mul_path;
        spec.precision = "fp32";
        const oi::Status load_st = backend.load(spec);
        if (!load_st.ok()) {
            std::cerr << "white-box load(fp32) failed: " << load_st.message() << "\n";
        }
        CHECK(load_st.ok());
        if (!load_st.ok()) return;

        std::string hint;
        const oi::Status prop_st = backend.getCompiledProperty("INFERENCE_PRECISION_HINT", &hint);
        if (!prop_st.ok()) {
            std::cerr << "getCompiledProperty(INFERENCE_PRECISION_HINT) failed: "
                      << prop_st.message() << "\n";
        }
        CHECK(prop_st.ok());
        if (prop_st.ok()) {
            std::cout << "INFERENCE_PRECISION_HINT(fp32)=" << hint << "\n";
            CHECK(hint == "f32");
        }

        std::string perf_hint;
        const oi::Status perf_st = backend.getCompiledProperty("PERFORMANCE_HINT", &perf_hint);
        CHECK(perf_st.ok());
        if (perf_st.ok()) {
            CHECK(perf_hint == "LATENCY");
        }
    }

    // precision 为 "fp16" 时：若 CPU 的 OPTIMIZATION_CAPABILITIES 含 FP16，则应设为 f16 并可推理；
    // 否则应返回 kInvalidArgument。
    {
        oi::infer_openvino::OpenVinoBackend backend(ov_dir.u8string());

        oi::ModelSpec spec;
        spec.onnx_path = mul_path;
        spec.precision = "fp16";
        const oi::Status load_st = backend.load(spec);
        if (load_st.ok()) {
            std::string hint;
            const oi::Status prop_st =
                backend.getCompiledProperty("INFERENCE_PRECISION_HINT", &hint);
            CHECK(prop_st.ok());
            if (prop_st.ok()) {
                std::cout << "INFERENCE_PRECISION_HINT(fp16)=" << hint << "\n";
                CHECK(hint == "f16");
            }
            std::vector<oi::Tensor> out;
            CHECK(backend.infer({oi::Tensor{"x", {1, 3}, {1.5f, -2.0f, 4.0f}}}, &out).ok());
            if (out.size() == 1 && out[0].data.size() == 3) {
                CHECK(near(out[0].data[0], 3.0f, 1e-2f));
                CHECK(near(out[0].data[1], -4.0f, 1e-2f));
                CHECK(near(out[0].data[2], 8.0f, 1e-2f));
            }
        } else {
            std::cout << "fp16 rejected on this CPU: " << load_st.message() << "\n";
            CHECK(load_st.code() == oi::StatusCode::kInvalidArgument);
            CHECK(contains(load_st.message(), "fp16"));
        }
    }
}

void testCacheDirChinesePath(const oi::Registry& reg, const fs::path& base_dir,
                             const std::string& mul_path) {
    const fs::path cache_dir = base_dir / fs::u8path("模型缓存目录");
    fs::create_directories(cache_dir);

    const oi::Tensor input{"x", {1, 3}, {1.25f, -3.5f, 2.0f}};
    std::vector<oi::Tensor> out1;
    std::vector<oi::Tensor> out2;

    for (int round = 0; round < 2; ++round) {
        std::unique_ptr<oi::IInferenceBackend> backend;
        CHECK(reg.createBackend("infer.openvino", &backend).ok());
        if (!backend) return;

        oi::ModelSpec spec;
        spec.onnx_path = mul_path;
        spec.options["openvino.cache_dir"] = cache_dir.u8string();
        const oi::Status load_st = backend->load(spec);
        if (!load_st.ok()) {
            std::cerr << "load(cache_dir round " << round << ") failed: " << load_st.message()
                      << "\n";
        }
        CHECK(load_st.ok());
        if (!load_st.ok()) return;

        auto& out = (round == 0) ? out1 : out2;
        CHECK(backend->infer({input}, &out).ok());
    }

    std::size_t cached_files = 0;
    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(cache_dir, ec)) {
        if (entry.is_regular_file(ec)) ++cached_files;
    }
    std::cout << "cache_dir regular file count: " << cached_files << "\n";
    CHECK(!ec && cached_files > 0);

    CHECK(out1.size() == 1 && out2.size() == 1);
    if (out1.size() == 1 && out2.size() == 1) {
        CHECK(out1[0].data.size() == 3 && out2[0].data.size() == 3);
        for (std::size_t i = 0; i < 3 && i < out1[0].data.size() && i < out2[0].data.size(); ++i) {
            CHECK(near(out1[0].data[i], out2[0].data[i], 0.0f));
        }
    }
}

void testLoadErrorsAndOptions(const oi::Registry& reg, const fs::path& dir,
                              const std::string& mul_path, const std::string& broken_path,
                              const std::string& f16_path) {
    auto tryLoad = [&reg](const oi::ModelSpec& spec) -> oi::Status {
        std::unique_ptr<oi::IInferenceBackend> backend;
        oi::Status st = reg.createBackend("infer.openvino", &backend);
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
        spec.precision = "int8";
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
        spec.device = "npu";
        CHECK(tryLoad(spec).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        oi::ModelSpec spec;
        spec.onnx_path = mul_path;
        spec.device = "gpu:abc";
        CHECK(tryLoad(spec).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        oi::ModelSpec spec;
        spec.onnx_path = mul_path;
        spec.options["openvino.nope"] = "1";
        CHECK(tryLoad(spec).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        oi::ModelSpec spec;
        spec.onnx_path = mul_path;
        spec.options["openvino.num_threads"] = "abc";
        CHECK(tryLoad(spec).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        oi::ModelSpec spec;
        spec.onnx_path = mul_path;
        spec.options["openvino.num_threads"] = "-1";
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
    // 其它后端前缀的选项被忽略，合法的 openvino.num_threads 可以正常加载。
    {
        oi::ModelSpec spec;
        spec.onnx_path = mul_path;
        spec.device = "cpu";
        spec.options["onnxruntime.intra_op_threads"] = "4";
        spec.options["openvino.num_threads"] = "2";
        const oi::Status st = tryLoad(spec);
        if (!st.ok()) std::cerr << "load(with options) failed: " << st.message() << "\n";
        CHECK(st.ok());
    }
    // device = "gpu"：没有 Intel 核显的机器（包括 Mac 和 CI）返回 kUnavailable。
    {
        std::unique_ptr<oi::IInferenceBackend> backend;
        CHECK(reg.createBackend("infer.openvino", &backend).ok());
        if (backend) {
            oi::ModelSpec spec;
            spec.onnx_path = mul_path;
            spec.device = "gpu";
            const oi::Status st = backend->load(spec);
#if defined(__APPLE__)
            CHECK(st.code() == oi::StatusCode::kUnavailable);
#else
            if (st.ok()) {
                std::vector<oi::Tensor> out;
                CHECK(backend->infer({oi::Tensor{"x", {1, 3}, {1.0f, 2.0f, 3.0f}}}, &out).ok());
            } else {
                CHECK(st.code() == oi::StatusCode::kUnavailable);
            }
#endif
        }
    }
}

}  // namespace

int main() {
    oi::Registry reg;
    oi::PluginLoader loader;
    const oi::Status load_st = loader.load(OI_INFER_OPENVINO_PLUGIN_PATH, reg);
    if (!load_st.ok()) std::cerr << "failed to load plugin: " << load_st.message() << "\n";
    CHECK(load_st.ok());
    if (!load_st.ok()) return g_failures;

    testRegistrationAndRuntimeFiles(reg);
#if defined(OI_INFER_ONNXRUNTIME_PLUGIN_PATH)
    testPriorityOverOnnxRuntime();
#endif

    const fs::path dir = makeUniqueTempDir("oi_openvino后端测试");
    const std::string mul_path = writeBytes(dir, "乘法模型.onnx", buildMul2Model());
    const std::string cast_path = writeBytes(dir, "类型转换.onnx", buildCastInt64Model());
    const std::string bool_path = writeBytes(dir, "布尔模型.onnx", buildBoolIdentityModel());
    const std::string f16_path = writeBytes(dir, "半精度.onnx", buildFloat16Model());
    const Bytes garbage = {'n', 'o', 't', '-', 'o', 'n', 'n', 'x'};
    const std::string broken_path = writeBytes(dir, "坏模型.onnx", garbage);

    testMulModel(reg, mul_path);
    testCastAndBoolModels(reg, cast_path, bool_path);
    testPrecisionHints(mul_path);
    testCacheDirChinesePath(reg, dir, mul_path);
    testLoadErrorsAndOptions(reg, dir, mul_path, broken_path, f16_path);

    std::error_code ec;
    fs::remove_all(dir, ec);

    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
