// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// infer.tensorrt 真正调用 TensorRT for RTX 的部分，用 NVIDIA
// 开发包里的运行库测。编译模型不用显卡；要显卡
// 的只测出错时怎么说，在显卡上推理对不对由界面里的“显卡检查”在现场测。退出码 = 失败的检查数。
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "../common/onnx_test_models.h"
#include "fake_cuda.h"
#include "oi/platform.h"
#include "trt_runtime.h"

namespace fs = std::filesystem;
namespace trt = oi::tensorrt;
using namespace oi::infer_tensorrt;
using namespace oi::test_onnx;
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

const std::vector<std::string> kDrivers = {OI_FAKE_CUDA_PATH};

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

std::string text(const Bytes& bytes) { return {bytes.begin(), bytes.end()}; }

Bytes int64List(const std::string& name, const std::vector<std::int64_t>& values) {
    Bytes tensor;
    appendInt64Field(tensor, 1, static_cast<std::int64_t>(values.size()));  // dims
    appendInt64Field(tensor, 2, kOnnxInt64);
    appendStringField(tensor, 8, name);
    Bytes raw;
    for (const std::int64_t v : values) {
        for (int i = 0; i < 8; ++i) {
            raw.push_back(
                static_cast<std::uint8_t>((static_cast<std::uint64_t>(v) >> (8 * i)) & 0xFFu));
        }
    }
    appendBytesField(tensor, 9, raw.data(), raw.size());
    return tensor;
}

// 和 Dinomaly 一样：全部排序，取 [start, end) 这一段。
Bytes sortAndSlice(std::int64_t count, std::int64_t start, std::int64_t end) {
    return makeModel(
        "sort",
        {makeNode("sort", "TopK", {"x", "k"}, {"values", "indices"}),
         makeNode("slice", "Slice", {"values", "start", "end", "axes"}, {"y"})},
        {int64List("k", {count}), int64List("start", {start}), int64List("end", {end}),
         int64List("axes", {1})},
        {makeTensorValueInfo("x", kOnnxFloat, {DimSpec::Dynamic("N"), DimSpec::Static(count)})},
        {makeTensorValueInfo("y", kOnnxFloat,
                             {DimSpec::Dynamic("N"), DimSpec::Static(end - start)})});
}

std::shared_ptr<IGpuRuntime> open() {
    std::shared_ptr<IGpuRuntime> runtime;
    std::string reason = "?";
    const Status st = openTrtRuntime(OI_TENSORRT_RUNTIME_DIR, kDrivers, &runtime, &reason);
    if (!st.ok()) std::cerr << reason << ": " << st.message() << "\n";
    CHECK(st.ok() && reason.empty() && runtime != nullptr);
    return runtime;
}

void testOpen() {
    std::shared_ptr<IGpuRuntime> runtime;
    std::string reason;
    for (const std::string dir : {"", "/no/such/dir"}) {
        const Status st = openTrtRuntime(dir, kDrivers, &runtime, &reason);
        CHECK(st.code() == StatusCode::kUnavailable && reason == trt::kRuntimeMissing);
    }
    CHECK(
        !openTrtRuntime(OI_TENSORRT_RUNTIME_DIR, {"/no/such/libcuda.so"}, &runtime, &reason).ok() &&
        reason == trt::kGpuNotAccessible && runtime == nullptr);

    // 文件都在，内容是坏的。
    const fs::path broken = makeUniqueTempDir("坏的运行库");
    for (const auto& file : fs::directory_iterator(fs::u8path(OI_TENSORRT_RUNTIME_DIR))) {
        writeBytes(broken, file.path().filename().u8string(), {'x'});
    }
    const Status st = openTrtRuntime(broken.u8string(), kDrivers, &runtime, &reason);
    CHECK(st.code() == StatusCode::kUnavailable && reason == trt::kRuntimeBroken);
    std::error_code ec;
    fs::remove_all(broken, ec);

    runtime = open();
    if (!runtime) return;
    CHECK(runtime->version() == "1.8.2.18" && runtime->driverVersion() == "12.9");
    CHECK(runtime->devices().size() == 1 && runtime->devices()[0].supported);
}

void testCompile() {
    const auto runtime = open();
    if (!runtime) return;
    using Shapes = std::vector<std::vector<std::int64_t>>;
    const auto compile = [&](const Bytes& model, std::string* engine, bool turing = false,
                             const Shapes& shapes = {}) {
        const Status st = runtime->compile(text(model), shapes, turing, engine);
        if (!st.ok()) std::cerr << "  " << st.message() << "\n";
        return st;
    };
    std::string engine;
    // 批大小是动态的，固定成 1。
    CHECK(compile(buildMul2Model(), &engine).ok() && engine.size() > 100);
    // 排序的个数超过 3840：只取得到前面一段时改成只排那么多，别的照样编不了。
    CHECK(compile(sortAndSlice(5000, 0, 50), &engine).ok());
    CHECK(compile(sortAndSlice(5000, 0, 3840), &engine).ok());
    CHECK(!compile(sortAndSlice(5000, 0, 3841), &engine).ok());
    // 倒着数的最后 50 个不在最大的 3840 个里。
    CHECK(!compile(sortAndSlice(5000, 4950, 5000), &engine).ok());

    // 矩阵乘法的结果既是模型的输出，又接着往下算。给 GTX 16、RTX 20 系列的另编一份。
    const Bytes multiply = makeModel(
        "multiply",
        {makeNode("multiply", "MatMul", {"x", "x"}, {"y"}), makeNode("relu", "Relu", {"y"}, {"z"})},
        {}, {makeTensorValueInfo("x", kOnnxFloat, {DimSpec::Static(4), DimSpec::Static(4)})},
        {makeTensorValueInfo("z", kOnnxFloat, {DimSpec::Static(4), DimSpec::Static(4)}),
         makeTensorValueInfo("y", kOnnxFloat, {DimSpec::Static(4), DimSpec::Static(4)})});
    std::string turing;
    CHECK(compile(multiply, &engine).ok());
    CHECK(compile(multiply, &turing, true).ok() && turing != engine);

    Status st = compile(makeModel("bad", {makeNode("n", "NoSuchOperator", {"x"}, {"y"})}, {},
                                  {makeTensorValueInfo("x", kOnnxFloat, {DimSpec::Static(2)})},
                                  {makeTensorValueInfo("y", kOnnxFloat, {DimSpec::Static(2)})}),
                        &engine);
    CHECK(st.code() == StatusCode::kInvalidArgument && contains(st.message(), "NoSuchOperator"));
    // 除了批大小还有不固定的尺寸：要照 ModelSpec::static_shapes 填，个数对不上的当作没给。
    const Bytes any_width = makeModel(
        "shape", {makeNode("n", "Relu", {"x"}, {"y"})}, {},
        {makeTensorValueInfo("x", kOnnxFloat, {DimSpec::Dynamic("N"), DimSpec::Dynamic("W")})},
        {makeTensorValueInfo("y", kOnnxFloat, {DimSpec::Dynamic("N"), DimSpec::Dynamic("W")})});
    for (const Shapes& shapes : {Shapes{}, Shapes{{1, 2, 3}}, Shapes{{1, 0}}}) {
        st = compile(any_width, &engine, false, shapes);
        CHECK(st.code() == StatusCode::kInvalidArgument && contains(st.message(), "'x'"));
    }
    std::string wide;
    CHECK(compile(any_width, &engine, false, {{1, 320}}).ok());
    CHECK(compile(any_width, &wide, false, {{1, 640}}).ok() && wide != engine);
    st = runtime->compile("not a model", {}, false, &engine);
    CHECK(st.code() == StatusCode::kInvalidArgument && !st.message().empty());
}

}  // namespace

int main() {
    testOpen();
    testCompile();
    if (g_failures == 0) std::cout << "TensorRT runtime tests passed\n";
    return g_failures;
}
