// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// detect.rf_detr 插件测试：使用假推理后端（无需真实模型）验证预处理、解码、坐标换算、
// 许可证闸门与各类错误处理。退出码 = 失败的检查数。
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <opencv2/imgproc.hpp>
#include <random>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "oi/cv_bridge.h"
#include "oi/flow.h"
#include "oi/inference.h"
#include "oi/plugin_loader.h"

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

bool near(double a, double b, double tol = 1e-5) {
    return std::isfinite(a) && std::fabs(a - b) <= tol;
}

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

// ---------- 假推理后端（参照 tests/core/test_flow.cpp 的 DoubleBackend） ----------

struct FakeConfig {
    std::vector<oi::TensorDesc> inputs;
    std::vector<oi::TensorDesc> outputs;
    std::vector<oi::Tensor> next_outputs;
    // 记录最近一次 load() 收到的 ModelSpec，并支持注入 load() 失败。
    oi::ModelSpec last_spec;
    oi::Status next_load_status = oi::Status::Ok();
    // 记录最近一次 infer() 收到的输入张量与数据指针，便于校验预处理和缓冲区复用。
    oi::Tensor last_input;
    const float* last_input_ptr = nullptr;
    int infer_calls = 0;
};

FakeConfig g_fake;
std::atomic<int> g_load_calls{0};
std::atomic<int> g_inputs_calls{0};
std::atomic<int> g_outputs_calls{0};

class FakeDetectBackend : public oi::IInferenceBackend {
public:
    oi::BackendInfo info() const override {
        oi::BackendInfo i;
        i.name = "infer.fake_detect";
        i.version = "0.0.1";
        i.license = "Apache-2.0";
        i.priority = 100;
        return i;
    }

    bool available() const override { return true; }

    oi::Status load(const oi::ModelSpec& spec) override {
        g_load_calls.fetch_add(1, std::memory_order_relaxed);
        if (loaded_) return {oi::StatusCode::kFailedPrecondition, "already loaded"};
        g_fake.last_spec = spec;
        if (!g_fake.next_load_status.ok()) return g_fake.next_load_status;
        if (spec.onnx_path.empty()) return {oi::StatusCode::kInvalidArgument, "empty onnx_path"};
        loaded_ = true;
        return oi::Status::Ok();
    }

    std::vector<oi::TensorDesc> inputs() const override {
        g_inputs_calls.fetch_add(1, std::memory_order_relaxed);
        return loaded_ ? g_fake.inputs : std::vector<oi::TensorDesc>{};
    }

    std::vector<oi::TensorDesc> outputs() const override {
        g_outputs_calls.fetch_add(1, std::memory_order_relaxed);
        return loaded_ ? g_fake.outputs : std::vector<oi::TensorDesc>{};
    }

    oi::Status infer(const std::vector<oi::Tensor>& in, std::vector<oi::Tensor>* out) override {
        if (!loaded_) return {oi::StatusCode::kFailedPrecondition, "not loaded"};
        if (in.size() != 1 || out == nullptr) {
            return {oi::StatusCode::kInvalidArgument, "bad infer call"};
        }
        g_fake.last_input = in[0];
        g_fake.last_input_ptr = in[0].data.data();
        ++g_fake.infer_calls;

        out->resize(g_fake.next_outputs.size());
        for (std::size_t i = 0; i < g_fake.next_outputs.size(); ++i) {
            (*out)[i].name = g_fake.next_outputs[i].name;
            (*out)[i].shape = g_fake.next_outputs[i].shape;
            (*out)[i].data.assign(g_fake.next_outputs[i].data.begin(),
                                  g_fake.next_outputs[i].data.end());
        }
        return oi::Status::Ok();
    }

private:
    bool loaded_ = false;
};

std::unique_ptr<oi::IInferenceBackend> makeFakeBackend() {
    return std::make_unique<FakeDetectBackend>();
}

// ---------- 辅助函数 ----------

std::string writeModelDir(const fs::path& dir, const std::string& meta_json,
                          bool write_meta = true) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const fs::path onnx_path = dir / "model.onnx";
    std::ofstream(onnx_path, std::ios::binary) << "";
    if (write_meta) {
        std::ofstream(dir / "model.json", std::ios::binary) << meta_json;
    }
    return onnx_path.u8string();
}

std::string makeMetaJson(int w, int h, int ch, const std::string& color,
                         const std::string& mean_json, const std::string& std_json,
                         const std::string& classes_json, int max_det = 300,
                         const std::string& task = "detect",
                         const std::string& arch = "rf-detr-medium",
                         const std::string& license = "Apache-2.0") {
    return "{\n"
           "  \"schema_version\": 2,\n"
           "  \"name\": \"test-rfdetr\",\n"
           "  \"task\": \"" +
           task +
           "\",\n"
           "  \"architecture\": \"" +
           arch +
           "\",\n"
           "  \"license\": \"" +
           license +
           "\",\n"
           "  \"input_width\": " +
           std::to_string(w) +
           ",\n"
           "  \"input_height\": " +
           std::to_string(h) +
           ",\n"
           "  \"input_channels\": " +
           std::to_string(ch) +
           ",\n"
           "  \"color\": \"" +
           color +
           "\",\n"
           "  \"resize\": \"stretch\",\n"
           "  \"mean\": " +
           mean_json +
           ",\n"
           "  \"std\": " +
           std_json +
           ",\n"
           "  \"classes\": " +
           classes_json +
           ",\n"
           "  \"max_detections\": " +
           std::to_string(max_det) +
           ",\n"
           "  \"onnx_opset\": 17\n"
           "}\n";
}

void setFakeShape(int batch, int ch, int h, int w, int q, int c, bool reverse_outputs = false) {
    g_fake = FakeConfig{};
    g_fake.inputs = {{"input", {batch, ch, h, w}}};
    oi::TensorDesc dets{"dets", {1, q, 4}};
    oi::TensorDesc labels{"labels", {1, q, c}};
    oi::Tensor dets_t{"dets", {1, q, 4}, std::vector<float>(static_cast<std::size_t>(q) * 4, 0.0f)};
    oi::Tensor labels_t{
        "labels", {1, q, c}, std::vector<float>(static_cast<std::size_t>(q) * c, -10.0f)};
    if (reverse_outputs) {
        g_fake.outputs = {labels, dets};
        g_fake.next_outputs = {labels_t, dets_t};
    } else {
        g_fake.outputs = {dets, labels};
        g_fake.next_outputs = {dets_t, labels_t};
    }
}

std::unique_ptr<oi::IOperator> createAndInit(const oi::Registry& reg, const oi::Params& params,
                                             oi::Status* out_status, bool set_host = true) {
    auto op = reg.create("detect.rf_detr");
    if (!op) {
        *out_status = {oi::StatusCode::kNotFound, "detect.rf_detr not registered"};
        return nullptr;
    }
    if (set_host) op->setHost({&reg});
    *out_status = op->init(params);
    return op;
}

// ---------- 测试用例 ----------

void testInfo(const oi::Registry& reg) {
    auto op = reg.create("detect.rf_detr");
    CHECK(op != nullptr);
    if (!op) return;
    const oi::OperatorInfo info = op->info();
    CHECK(info.name == "detect.rf_detr");
    CHECK(info.label == "目标检测");
    CHECK(info.version == "0.2.0");
    CHECK(info.license == "Apache-2.0 AND Zlib");
    CHECK(contains(info.summary, "RF-DETR") && contains(info.summary, "D-FINE"));
    CHECK(contains(info.summary, "0.5"));
    CHECK(info.inputs.size() == 1 && info.inputs[0].name == "image" &&
          info.inputs[0].type == "Image");
    CHECK(info.outputs.size() == 2 && info.outputs[0].name == "detections" &&
          info.outputs[0].type == "std::vector<Detection>" && info.outputs[1].name == "count" &&
          info.outputs[1].type == "std::int64_t");
    CHECK(info.params.size() == 6);
    bool has_device = false;
    bool has_precision = false;
    for (const auto& p : info.params) {
        if (p.name == "device") {
            const auto* def = std::get_if<std::string>(&p.default_value);
            has_device = (def != nullptr && *def == "auto");
        } else if (p.name == "precision") {
            const auto* def = std::get_if<std::string>(&p.default_value);
            has_precision = (def != nullptr && *def == "fp32");
        }
    }
    CHECK(has_device && has_precision);
}

void testDeviceAndPrecisionForwarding(const oi::Registry& reg, const fs::path& root) {
    const std::string meta =
        makeMetaJson(4, 4, 3, "rgb", "[0.0, 0.0, 0.0]", "[1.0, 1.0, 1.0]", R"(["", "person"])");
    const std::string onnx = writeModelDir(root / fs::u8path("设备与精度参数"), meta);

    // 默认不写 device / precision 时，原样传入 "auto" 与 "fp32"。
    {
        setFakeShape(1, 3, 4, 4, 2, 2);
        oi::Status st;
        auto op = createAndInit(reg, {{"model_path", onnx}}, &st);
        CHECK(st.ok());
        CHECK(g_fake.last_spec.device == "auto");
        CHECK(g_fake.last_spec.precision == "fp32");
    }

    // 显式指定 device / precision 时，原样填入 ModelSpec。
    {
        setFakeShape(1, 3, 4, 4, 2, 2);
        oi::Status st;
        auto op = createAndInit(reg,
                                {{"model_path", onnx},
                                 {"device", std::string("gpu:0")},
                                 {"precision", std::string("fp16")}},
                                &st);
        CHECK(st.ok());
        CHECK(g_fake.last_spec.device == "gpu:0");
        CHECK(g_fake.last_spec.precision == "fp16");
    }

    // 非字符串类型报错。
    {
        setFakeShape(1, 3, 4, 4, 2, 2);
        oi::Status st;
        createAndInit(reg, {{"model_path", onnx}, {"device", std::int64_t{0}}}, &st);
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
        createAndInit(reg, {{"model_path", onnx}, {"precision", std::int64_t{16}}}, &st);
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
    }

    // 后端不支持指定的 device 或 precision 时，init() 透传后端返回的错误。
    {
        setFakeShape(1, 3, 4, 4, 2, 2);
        g_fake.next_load_status = {oi::StatusCode::kUnavailable, "GPU device unavailable"};
        oi::Status st;
        createAndInit(reg, {{"model_path", onnx}, {"device", std::string("gpu")}}, &st);
        CHECK(st.code() == oi::StatusCode::kUnavailable && contains(st.message(), "GPU"));
        CHECK(g_fake.last_spec.device == "gpu");
    }
    {
        setFakeShape(1, 3, 4, 4, 2, 2);
        g_fake.next_load_status = {oi::StatusCode::kInvalidArgument, "unsupported precision int8"};
        oi::Status st;
        createAndInit(reg, {{"model_path", onnx}, {"precision", std::string("int8")}}, &st);
        CHECK(st.code() == oi::StatusCode::kInvalidArgument && contains(st.message(), "int8"));
        CHECK(g_fake.last_spec.precision == "int8");
    }
}

void testPreprocessNoResize(const oi::Registry& reg, const fs::path& root) {
    // 2x2 小图，无缩放，逐元素核对各深度和通道组合。
    const std::string rgb_meta =
        makeMetaJson(2, 2, 3, "rgb", "[0.1, 0.2, 0.3]", "[0.5, 0.4, 0.2]", R"(["", "obj"])");
    const std::string rgb_onnx = writeModelDir(root / fs::u8path("预处理_rgb"), rgb_meta);

    // 1. U8 BGR -> RGB，除以 255，(x - mean) / std，NCHW 排列。
    {
        setFakeShape(1, 3, 2, 2, 1, 2);
        oi::Status st;
        auto op = createAndInit(reg, {{"model_path", rgb_onnx}}, &st);
        CHECK(st.ok());
        if (!st.ok()) return;

        oi::Image img = oi::Image::allocate(2, 2, 3, oi::PixelDepth::kU8);
        // 像素 BGR: (0,0)=(51,102,153), (1,0)=(255,0,51), (0,1)=(0,255,102), (1,1)=(102,51,255)
        const std::uint8_t px[12] = {51, 102, 153, 255, 0, 51, 0, 255, 102, 102, 51, 255};
        for (int i = 0; i < 12; ++i) img.data[i] = px[i];

        oi::Context ctx;
        ctx.set("in.image", img);
        CHECK(op->run(ctx, {"in.image"}, {"det.detections", "det.count"}).ok());
        CHECK((g_fake.last_input.shape == std::vector<std::int64_t>{1, 3, 2, 2}));
        CHECK(g_fake.last_input.data.size() == 12);
        const float mean[3] = {0.1f, 0.2f, 0.3f};
        const float sd[3] = {0.5f, 0.4f, 0.2f};
        for (int p = 0; p < 4; ++p) {
            const float rgb[3] = {px[p * 3 + 2] / 255.0f, px[p * 3 + 1] / 255.0f,
                                  px[p * 3 + 0] / 255.0f};
            for (int c = 0; c < 3; ++c) {
                const float want = (rgb[c] - mean[c]) / sd[c];
                CHECK(
                    near(g_fake.last_input.data[static_cast<std::size_t>(c) * 4 + p], want, 1e-5));
            }
        }
    }

    // 2. U16：65535 -> 1.0，257*k + 256 与 257*k 结果完全相同。
    {
        const std::string u16_meta = makeMetaJson(2, 2, 1, "gray", "[0.0]", "[1.0]", R"(["obj"])");
        const std::string u16_onnx = writeModelDir(root / fs::u8path("预处理_u16"), u16_meta);
        setFakeShape(1, 1, 2, 2, 1, 1);
        oi::Status st;
        auto op = createAndInit(reg, {{"model_path", u16_onnx}}, &st);
        CHECK(st.ok());
        if (st.ok()) {
            oi::Image img = oi::Image::allocate(2, 2, 1, oi::PixelDepth::kU16);
            auto* ptr = reinterpret_cast<std::uint16_t*>(img.data.get());
            ptr[0] = 65535;            // 65535 / 257 = 255 -> 1.0
            ptr[1] = 257 * 100;        // 100 / 255
            ptr[2] = 257 * 100 + 256;  // 同样整除 257 得 100 -> 100 / 255
            ptr[3] = 256;              // 256 / 257 = 0 -> 0.0
            oi::Context ctx;
            ctx.set("in.image", img);
            CHECK(op->run(ctx, {"in.image"}, {"det.detections", "det.count"}).ok());
            CHECK(g_fake.last_input.data.size() == 4);
            if (g_fake.last_input.data.size() == 4) {
                CHECK(near(g_fake.last_input.data[0], 1.0, 1e-6));
                CHECK(near(g_fake.last_input.data[1], 100.0 / 255.0, 1e-6));
                CHECK(g_fake.last_input.data[1] == g_fake.last_input.data[2]);
                CHECK(g_fake.last_input.data[3] == 0.0f);
            }
        }
    }

    // 3. F32 原样（不再除 255）+ 1 通道给 3 通道模型复制 3 份 + 4 通道丢弃第 4 通道。
    {
        const std::string id_rgb =
            makeMetaJson(2, 2, 3, "rgb", "[0.0, 0.0, 0.0]", "[1.0, 1.0, 1.0]", R"(["obj"])");
        const std::string id_onnx = writeModelDir(root / fs::u8path("预处理_f32"), id_rgb);
        setFakeShape(1, 3, 2, 2, 1, 1);
        oi::Status st;
        auto op = createAndInit(reg, {{"model_path", id_onnx}}, &st);
        CHECK(st.ok());
        if (st.ok()) {
            // F32 单通道复制 3 份。
            oi::Image f32_gray = oi::Image::allocate(2, 2, 1, oi::PixelDepth::kF32);
            auto* f = reinterpret_cast<float*>(f32_gray.data.get());
            f[0] = 0.25f;
            f[1] = 0.5f;
            f[2] = 0.75f;
            f[3] = 1.0f;
            oi::Context ctx;
            ctx.set("in.image", f32_gray);
            CHECK(op->run(ctx, {"in.image"}, {"det.detections", "det.count"}).ok());
            CHECK(g_fake.last_input.data.size() == 12);
            for (int c = 0; c < 3; ++c) {
                for (int p = 0; p < 4; ++p) {
                    CHECK(near(g_fake.last_input.data[static_cast<std::size_t>(c) * 4 + p], f[p],
                               1e-6));
                }
            }

            // 4 通道 U8 BGRA -> RGB（丢弃 Alpha）。
            oi::Image bgra = oi::Image::allocate(2, 2, 4, oi::PixelDepth::kU8);
            for (int p = 0; p < 4; ++p) {
                bgra.data[static_cast<std::size_t>(p) * 4 + 0] = 51;   // B -> 0.2
                bgra.data[static_cast<std::size_t>(p) * 4 + 1] = 102;  // G -> 0.4
                bgra.data[static_cast<std::size_t>(p) * 4 + 2] = 153;  // R -> 0.6
                bgra.data[static_cast<std::size_t>(p) * 4 + 3] = 123;  // A（应忽略）
            }
            ctx.set("in.image", bgra);
            CHECK(op->run(ctx, {"in.image"}, {"det.detections", "det.count"}).ok());
            for (int p = 0; p < 4; ++p) {
                CHECK(near(g_fake.last_input.data[0 * 4 + p], 153.0 / 255.0, 1e-6));
                CHECK(near(g_fake.last_input.data[1 * 4 + p], 102.0 / 255.0, 1e-6));
                CHECK(near(g_fake.last_input.data[2 * 4 + p], 51.0 / 255.0, 1e-6));
            }
        }
    }

    // 4. 3 通道给 gray 模型（COLOR_BGR2GRAY）。
    {
        const std::string gray_meta = makeMetaJson(2, 2, 1, "gray", "[0.0]", "[1.0]", R"(["obj"])");
        const std::string gray_onnx = writeModelDir(root / fs::u8path("预处理_gray"), gray_meta);
        setFakeShape(1, 1, 2, 2, 1, 1);
        oi::Status st;
        auto op = createAndInit(reg, {{"model_path", gray_onnx}}, &st);
        CHECK(st.ok());
        if (st.ok()) {
            oi::Image bgr = oi::Image::allocate(2, 2, 3, oi::PixelDepth::kU8);
            const std::uint8_t px[12] = {10, 80, 200, 30, 120, 60, 255, 0, 0, 0, 255, 255};
            for (int i = 0; i < 12; ++i) bgr.data[i] = px[i];
            cv::Mat f32;
            oi::toMat(bgr).convertTo(f32, CV_32F, 1.0 / 255.0);
            cv::Mat want_gray;
            cv::cvtColor(f32, want_gray, cv::COLOR_BGR2GRAY);

            oi::Context ctx;
            ctx.set("in.image", bgr);
            CHECK(op->run(ctx, {"in.image"}, {"det.detections", "det.count"}).ok());
            CHECK(g_fake.last_input.data.size() == 4);
            for (int y = 0; y < 2; ++y) {
                for (int x = 0; x < 2; ++x) {
                    CHECK(near(g_fake.last_input.data[static_cast<std::size_t>(y) * 2 + x],
                               want_gray.at<float>(y, x), 1e-6));
                }
            }
        }
    }

    // 5. bgr 模型不换通道。
    {
        const std::string bgr_meta =
            makeMetaJson(2, 2, 3, "bgr", "[0.0, 0.0, 0.0]", "[1.0, 1.0, 1.0]", R"(["obj"])");
        const std::string bgr_onnx = writeModelDir(root / fs::u8path("预处理_bgr"), bgr_meta);
        setFakeShape(1, 3, 2, 2, 1, 1);
        oi::Status st;
        auto op = createAndInit(reg, {{"model_path", bgr_onnx}}, &st);
        CHECK(st.ok());
        if (st.ok()) {
            oi::Image bgr = oi::Image::allocate(2, 2, 3, oi::PixelDepth::kU8);
            for (int p = 0; p < 4; ++p) {
                bgr.data[static_cast<std::size_t>(p) * 3 + 0] = 51;   // B
                bgr.data[static_cast<std::size_t>(p) * 3 + 1] = 102;  // G
                bgr.data[static_cast<std::size_t>(p) * 3 + 2] = 153;  // R
            }
            oi::Context ctx;
            ctx.set("in.image", bgr);
            CHECK(op->run(ctx, {"in.image"}, {"det.detections", "det.count"}).ok());
            for (int p = 0; p < 4; ++p) {
                CHECK(near(g_fake.last_input.data[0 * 4 + p], 51.0 / 255.0, 1e-6));
                CHECK(near(g_fake.last_input.data[1 * 4 + p], 102.0 / 255.0, 1e-6));
                CHECK(near(g_fake.last_input.data[2 * 4 + p], 153.0 / 255.0, 1e-6));
            }
        }
    }
}

void testPreprocessResize(const oi::Registry& reg, const fs::path& root) {
    // 5x3 BGR 缩放到 4x4 RGB，对照手工 cv::resize(INTER_LINEAR) + 归一化结果。
    const std::string meta = makeMetaJson(4, 4, 3, "rgb", "[0.485, 0.456, 0.406]",
                                          "[0.229, 0.224, 0.225]", R"(["obj"])");
    const std::string onnx = writeModelDir(root / fs::u8path("预处理_缩放"), meta);
    setFakeShape(-1, 3, 4, 4, 1, 1);  // 同时测试输入动态 batch = -1

    oi::Status st;
    auto op = createAndInit(reg, {{"model_path", onnx}}, &st);
    CHECK(st.ok());
    if (!st.ok()) return;

    oi::Image img = oi::Image::allocate(5, 3, 3, oi::PixelDepth::kU8);
    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 5; ++x) {
            const std::size_t off = (static_cast<std::size_t>(y) * 5 + x) * 3;
            img.data[off + 0] = static_cast<std::uint8_t>(x * 40 + y * 10);
            img.data[off + 1] = static_cast<std::uint8_t>(20 + y * 70);
            img.data[off + 2] = static_cast<std::uint8_t>(200 - x * 30);
        }
    }

    cv::Mat f32, rgb, resized;
    oi::toMat(img).convertTo(f32, CV_32F, 1.0 / 255.0);
    cv::cvtColor(f32, rgb, cv::COLOR_BGR2RGB);
    cv::resize(rgb, resized, cv::Size(4, 4), 0.0, 0.0, cv::INTER_LINEAR);

    oi::Context ctx;
    ctx.set("in.image", img);
    CHECK(op->run(ctx, {"in.image"}, {"det.detections", "det.count"}).ok());
    CHECK(g_fake.last_input.data.size() == 3 * 16);

    const float mean[3] = {0.485f, 0.456f, 0.406f};
    const float sd[3] = {0.229f, 0.224f, 0.225f};
    for (int c = 0; c < 3; ++c) {
        for (int y = 0; y < 4; ++y) {
            for (int x = 0; x < 4; ++x) {
                const float v = resized.at<cv::Vec3f>(y, x)[c];
                const float want = (v - mean[c]) / sd[c];
                const std::size_t idx =
                    static_cast<std::size_t>(c) * 16 + static_cast<std::size_t>(y) * 4 + x;
                CHECK(near(g_fake.last_input.data[idx], want, 1e-6));
            }
        }
    }
}

void testDecodeAndRepeatability(const oi::Registry& reg, const fs::path& root) {
    // 3 个查询 Q=3，4 个槽位 C=4：槽位 0 为空，1="cat"，2="dog"，3=""。
    // 同时使用反转的输出顺序（labels 在前、dets 在后），测试按名字找输出。
    const std::string meta = makeMetaJson(2, 2, 3, "rgb", "[0.0, 0.0, 0.0]", "[1.0, 1.0, 1.0]",
                                          R"(["", "cat", "dog", ""])", /*max_det=*/4);
    const std::string onnx = writeModelDir(root / fs::u8path("解码测试"), meta);

    // 准备 3 个框（原图 100x50）：
    // q=0: 中心 (0.5, 0.5), 宽高 (0.4, 0.4) -> xyxy=(30, 15, 70, 35) -> oi cx=49.5, cy=24.5, w=40,
    // h=20 q=1: 越界框 (0.05, 0.95), 宽高 (0.2, 0.2) -> xyxy=(-5->0, 42.5, 15, 52.5->50) -> oi
    // cx=7.0, cy=45.75, w=15, h=7.5 q=2: 中心 (0.2, 0.2), 宽高 (0.2, 0.2) -> xyxy=(10, 5, 30, 15)
    // -> oi cx=19.5, cy=9.5, w=20, h=10
    auto setupFakeOutputs = []() {
        setFakeShape(1, 3, 2, 2, 3, 4, /*reverse_outputs=*/true);
        // next_outputs[0] = labels, next_outputs[1] = dets
        g_fake.next_outputs[1].data = {
            0.5f,  0.5f,  0.4f, 0.4f,  // q=0
            0.05f, 0.95f, 0.2f, 0.2f,  // q=1（越界裁剪）
            0.2f,  0.2f,  0.2f, 0.2f,  // q=2
        };
        // logits：sigmoid(0) == 0.5（严格大于 0.5 不保留）；
        // q=0, c=0（空槽位）logit=3.0（最高分，应占 top-K 的一个名额但最终不报告）；
        // q=0, c=1（cat）logit=2.0；q=0, c=2（dog）logit=1.0（同一查询多类别）；
        // q=1, c=1（cat）logit=2.0（与 q=0,c=1 同分，下标 1*4+1=5 > 0*4+1=1，应排在后面）；
        // q=2, c=2（dog）logit=0.8（第 5 高，超过 K=4 应被截掉）；
        // q=2, c=1（cat）logit=0.0（恰好等于阈值 0.5，不保留）。
        g_fake.next_outputs[0].data = {
            3.0f,  2.0f, 1.0f,  -5.0f,  // q=0
            -5.0f, 2.0f, -5.0f, -5.0f,  // q=1
            -5.0f, 0.0f, 0.8f,  -5.0f,  // q=2
        };
    };

    setupFakeOutputs();
    oi::Status st;
    auto op = createAndInit(reg, {{"model_path", onnx}, {"score_threshold", 0.5}}, &st);
    CHECK(st.ok());
    if (!st.ok()) return;

    oi::Image img = oi::Image::allocate(100, 50, 3, oi::PixelDepth::kU8);
    oi::Context ctx;
    ctx.set("in.image", img);
    CHECK(op->run(ctx, {"in.image"}, {"det.detections", "det.count"}).ok());
    const float* first_in_ptr = g_fake.last_input_ptr;

    const auto* dets = ctx.get<std::vector<oi::Detection>>("det.detections");
    const auto* count = ctx.get<std::int64_t>("det.count");
    CHECK(dets != nullptr && count != nullptr);
    if (dets != nullptr && count != nullptr) {
        // top-4 为 (q=0,c=0 空)、(q=0,c=1)、(q=1,c=1)、(q=0,c=2)；去掉空槽位后剩 3 个。
        CHECK(*count == 3 && dets->size() == 3);
        if (dets->size() == 3) {
            const float s2 = 1.0f / (1.0f + std::exp(-2.0f));
            const float s1 = 1.0f / (1.0f + std::exp(-1.0f));

            // 第 0 个：q=0, c=1 (cat)
            CHECK((*dets)[0].class_id == 1 && (*dets)[0].class_name == "cat");
            CHECK(near((*dets)[0].confidence, s2, 1e-6));
            CHECK((*dets)[0].box.kind == oi::Region::Kind::kRect);
            CHECK(near((*dets)[0].box.cx, 49.5, 1e-6) && near((*dets)[0].box.cy, 24.5, 1e-6));
            CHECK(near((*dets)[0].box.width, 40.0, 1e-6) &&
                  near((*dets)[0].box.height, 20.0, 1e-6));
            CHECK((*dets)[0].mask.empty());

            // 第 1 个：q=1, c=1 (cat)（与第 0 个同分，展平下标更大故排在后面；框经裁剪）
            CHECK((*dets)[1].class_id == 1 && (*dets)[1].class_name == "cat");
            CHECK(near((*dets)[1].confidence, s2, 1e-6));
            CHECK(near((*dets)[1].box.cx, 7.0, 1e-5) && near((*dets)[1].box.cy, 45.75, 1e-5));
            CHECK(near((*dets)[1].box.width, 15.0, 1e-5) && near((*dets)[1].box.height, 7.5, 1e-5));

            // 第 2 个：q=0, c=2 (dog)（同一查询 q=0 的第二个类别）
            CHECK((*dets)[2].class_id == 2 && (*dets)[2].class_name == "dog");
            CHECK(near((*dets)[2].confidence, s1, 1e-6));
            CHECK(near((*dets)[2].box.cx, 49.5, 1e-6) && near((*dets)[2].box.cy, 24.5, 1e-6));
        }
    }

    // 同一实例连续运行第二次，结果完全相同且输入张量缓冲区指针不变。
    oi::Context ctx2;
    ctx2.set("in.image", img);
    CHECK(op->run(ctx2, {"in.image"}, {"det.detections", "det.count"}).ok());
    CHECK(g_fake.last_input_ptr == first_in_ptr);
    const auto* dets2 = ctx2.get<std::vector<oi::Detection>>("det.detections");
    const auto* count2 = ctx2.get<std::int64_t>("det.count");
    CHECK(dets != nullptr && dets2 != nullptr && count2 != nullptr && *count2 == 3 &&
          dets2->size() == dets->size());
    if (dets != nullptr && dets2 != nullptr && dets->size() == dets2->size()) {
        for (std::size_t i = 0; i < dets->size(); ++i) {
            CHECK((*dets)[i].class_id == (*dets2)[i].class_id &&
                  (*dets)[i].class_name == (*dets2)[i].class_name &&
                  (*dets)[i].confidence == (*dets2)[i].confidence &&
                  (*dets)[i].box.cx == (*dets2)[i].box.cx &&
                  (*dets)[i].box.cy == (*dets2)[i].box.cy &&
                  (*dets)[i].box.width == (*dets2)[i].box.width &&
                  (*dets)[i].box.height == (*dets2)[i].box.height);
        }
    }

    // max_detections 参数覆盖 model.json 的 4：改成 2 后只保留 (q=0,c=0 空) 和 (q=0,c=1)，输出 1
    // 个。
    setupFakeOutputs();
    auto op_k2 = createAndInit(
        reg, {{"model_path", onnx}, {"score_threshold", 0.5}, {"max_detections", std::int64_t{2}}},
        &st);
    CHECK(st.ok());
    if (st.ok()) {
        oi::Context ctx3;
        ctx3.set("in.image", img);
        CHECK(op_k2->run(ctx3, {"in.image"}, {"det.detections", "det.count"}).ok());
        const auto* dets3 = ctx3.get<std::vector<oi::Detection>>("det.detections");
        const auto* count3 = ctx3.get<std::int64_t>("det.count");
        CHECK(dets3 != nullptr && count3 != nullptr && *count3 == 1 && dets3->size() == 1);
        if (dets3 != nullptr && dets3->size() == 1) {
            CHECK((*dets3)[0].class_id == 1 && near((*dets3)[0].box.cx, 49.5, 1e-6));
        }
    }

    // max_detections 覆盖成 10：全部 4 个非空高于阈值的组合（包括 q=2,c=2）均保留，q=2,c=1（恰好
    // 0.5）仍不保留。
    setupFakeOutputs();
    auto op_k10 = createAndInit(
        reg, {{"model_path", onnx}, {"score_threshold", 0.5}, {"max_detections", std::int64_t{10}}},
        &st);
    CHECK(st.ok());
    if (st.ok()) {
        oi::Context ctx4;
        ctx4.set("in.image", img);
        CHECK(op_k10->run(ctx4, {"in.image"}, {"det.detections", "det.count"}).ok());
        const auto* dets4 = ctx4.get<std::vector<oi::Detection>>("det.detections");
        const auto* count4 = ctx4.get<std::int64_t>("det.count");
        CHECK(dets4 != nullptr && count4 != nullptr && *count4 == 4 && dets4->size() == 4);
    }
}

void testInitAndRunErrors(const oi::Registry& reg, const fs::path& root) {
    const std::string good_meta = makeMetaJson(4, 4, 3, "rgb", "[0.0, 0.0, 0.0]", "[1.0, 1.0, 1.0]",
                                               R"(["", "person", "car"])");
    const std::string good_onnx = writeModelDir(root / fs::u8path("错误测试_正常"), good_meta);

    oi::Status st;
    // 缺 model_path。
    setFakeShape(1, 3, 4, 4, 2, 3);
    createAndInit(reg, {}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    // model.json 不存在 -> kNotFound。
    const std::string no_meta_onnx =
        writeModelDir(root / fs::u8path("错误测试_无元数据"), "", /*write_meta=*/false);
    createAndInit(reg, {{"model_path", no_meta_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kNotFound);

    // task 不是 detect。
    const std::string seg_onnx = writeModelDir(
        root / fs::u8path("错误测试_任务"),
        makeMetaJson(4, 4, 3, "rgb", "[0,0,0]", "[1,1,1]", R"(["a"])", 10, "segment"));
    createAndInit(reg, {{"model_path", seg_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    // architecture 不以 rf-detr- 或 d-fine- 开头（或后缀为空）均报错。
    const std::string arch_onnx = writeModelDir(
        root / fs::u8path("错误测试_结构"),
        makeMetaJson(4, 4, 3, "rgb", "[0,0,0]", "[1,1,1]", R"(["a"])", 10, "detect", "yolo-x"));
    createAndInit(reg, {{"model_path", arch_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);
    CHECK(contains(st.message(), "rf-detr-") && contains(st.message(), "d-fine-"));

    for (const char* empty_suffix : {"rf-detr-", "d-fine-"}) {
        const std::string empty_onnx =
            writeModelDir(root / fs::u8path(std::string("错误测试_空后缀_") + empty_suffix),
                          makeMetaJson(4, 4, 3, "rgb", "[0,0,0]", "[1,1,1]", R"(["a"])", 10,
                                       "detect", empty_suffix));
        createAndInit(reg, {{"model_path", empty_onnx}}, &st);
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
    }

    // 许可证被拒（AGPL-3.0-only -> kPermissionDenied）。
    const std::string agpl_onnx =
        writeModelDir(root / fs::u8path("错误测试_许可"),
                      makeMetaJson(4, 4, 3, "rgb", "[0,0,0]", "[1,1,1]", R"(["a"])", 10, "detect",
                                   "rf-detr-medium", "AGPL-3.0-only"));
    createAndInit(reg, {{"model_path", agpl_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kPermissionDenied);

    // 未调用 setHost -> kFailedPrecondition。
    setFakeShape(1, 3, 4, 4, 2, 3);
    createAndInit(reg, {{"model_path", good_onnx}}, &st, /*set_host=*/false);
    CHECK(st.code() == oi::StatusCode::kFailedPrecondition);

    // 后端名字不存在 -> kNotFound。
    createAndInit(reg, {{"model_path", good_onnx}, {"backend", std::string("infer.nope")}}, &st);
    CHECK(st.code() == oi::StatusCode::kNotFound);

    // score_threshold 超出 0~1。
    createAndInit(reg, {{"model_path", good_onnx}, {"score_threshold", -0.01}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);
    createAndInit(reg, {{"model_path", good_onnx}, {"score_threshold", 1.01}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    // 输入形状与 model.json 不符。
    setFakeShape(1, 3, 8, 8, 2, 3);
    createAndInit(reg, {{"model_path", good_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    // C 和 classes 长度不同（model.json 有 3 个槽位，后端报告 4 个）。
    setFakeShape(1, 3, 4, 4, 2, 4);
    createAndInit(reg, {{"model_path", good_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    // 多一个输出。
    setFakeShape(1, 3, 4, 4, 2, 3);
    g_fake.outputs.push_back({"masks", {1, 2, 4, 4}});
    createAndInit(reg, {{"model_path", good_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    // run() 错误：未初始化、空图、不支持的通道数、不支持的位深。
    auto uninit_op = reg.create("detect.rf_detr");
    CHECK(uninit_op != nullptr);
    if (uninit_op) {
        oi::Context ctx;
        ctx.set("in.image", oi::Image::allocate(4, 4, 3, oi::PixelDepth::kU8));
        CHECK(uninit_op->run(ctx, {"in.image"}, {"det.detections", "det.count"}).code() ==
              oi::StatusCode::kFailedPrecondition);
    }

    setFakeShape(1, 3, 4, 4, 2, 3);
    auto op = createAndInit(reg, {{"model_path", good_onnx}}, &st);
    CHECK(st.ok());
    if (st.ok()) {
        oi::Context ctx;
        ctx.set("in.image", oi::Image{});
        CHECK(op->run(ctx, {"in.image"}, {"det.detections", "det.count"}).code() ==
              oi::StatusCode::kInvalidArgument);

        oi::Image two_ch = oi::Image::allocate(4, 4, 2, oi::PixelDepth::kU8);
        ctx.set("in.image", two_ch);
        CHECK(op->run(ctx, {"in.image"}, {"det.detections", "det.count"}).code() ==
              oi::StatusCode::kInvalidArgument);

        oi::Image bad_depth = oi::Image::allocate(4, 4, 3, oi::PixelDepth::kU8);
        bad_depth.depth = static_cast<oi::PixelDepth>(99);
        ctx.set("in.image", bad_depth);
        CHECK(op->run(ctx, {"in.image"}, {"det.detections", "det.count"}).code() ==
              oi::StatusCode::kInvalidArgument);
    }
}

void testSegmentModelHint(const oi::Registry& reg, const fs::path& root) {
    setFakeShape(1, 3, 4, 4, 2, 1);
    oi::Status st;
    const std::string seg_onnx =
        writeModelDir(root / fs::u8path("错误测试_分割模型提示"),
                      makeMetaJson(4, 4, 3, "rgb", "[0,0,0]", "[1,1,1]", R"(["a"])", 10, "segment",
                                   "rf-detr-seg-nano"));
    createAndInit(reg, {{"model_path", seg_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);
    CHECK(contains(st.message(), "segment.rf_detr"));
}

void testDFineModelNoEmptySlots(const oi::Registry& reg, const fs::path& root) {
    // d-fine-nano：无空类别槽位，mean 全 0、std 全 1，按同套解码输出全部类别。
    const std::string meta = makeMetaJson(4, 4, 3, "rgb", "[0.0, 0.0, 0.0]", "[1.0, 1.0, 1.0]",
                                          R"(["hole", "scratch"])", 300, "detect", "d-fine-nano");
    const std::string onnx = writeModelDir(root / fs::u8path("dfine_模型"), meta);
    setFakeShape(1, 3, 4, 4, 2, 2);
    g_fake.next_outputs[0].data = {0.5f, 0.5f, 0.2f, 0.4f, 0.25f, 0.75f, 0.1f, 0.2f};
    g_fake.next_outputs[1].data = {2.0f, -5.0f, -5.0f, 1.0f};

    oi::Status st;
    auto op = createAndInit(reg, {{"model_path", onnx}, {"score_threshold", 0.5}}, &st);
    CHECK(st.ok());
    if (!st.ok()) return;

    oi::Image img = oi::Image::allocate(100, 50, 3, oi::PixelDepth::kU8);
    oi::Context ctx;
    ctx.set("in.image", img);
    CHECK(op->run(ctx, {"in.image"}, {"det.detections", "det.count"}).ok());
    const auto* dets = ctx.get<std::vector<oi::Detection>>("det.detections");
    const auto* count = ctx.get<std::int64_t>("det.count");
    CHECK(dets != nullptr && count != nullptr && *count == 2 && dets->size() == 2);
    if (dets != nullptr && dets->size() == 2) {
        CHECK((*dets)[0].class_id == 0 && (*dets)[0].class_name == "hole");
        CHECK((*dets)[1].class_id == 1 && (*dets)[1].class_name == "scratch");
        CHECK(near((*dets)[0].box.cx, 49.5, 1e-5) && near((*dets)[0].box.width, 20.0, 1e-5));
        CHECK(near((*dets)[1].box.cx, 24.5, 1e-5) && near((*dets)[1].box.cy, 37.0, 1e-5));
    }
}

std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '\\') {
            out += "\\\\";
        } else if (c == '"') {
            out += "\\\"";
        } else {
            out += c;
        }
    }
    return out;
}

std::string makeDetectFlowJson(const std::string& params_json) {
    return "{\n"
           "  \"format\": \"openinspect.flow\",\n"
           "  \"version\": 1,\n"
           "  \"inputs\": [{\"name\": \"image\", \"type\": \"Image\"}],\n"
           "  \"nodes\": [{\n"
           "    \"id\": \"det\",\n"
           "    \"op\": \"detect.rf_detr\",\n"
           "    \"params\": {" +
           params_json +
           "},\n"
           "    \"inputs\": {\"image\": \"input.image\"}\n"
           "  }],\n"
           "  \"outputs\": [\"det.detections\", \"det.count\"]\n"
           "}\n";
}

void testModelReuseAndNeedsStop(const oi::Registry& reg, const fs::path& root) {
    // 1. 核对 needs_stop 标记与参数列表一致。
    auto probe = reg.create("detect.rf_detr");
    CHECK(probe != nullptr);
    if (!probe) return;
    const oi::OperatorInfo info = probe->info();
    const std::set<std::string> expected_needs_stop = {"model_path", "backend", "device",
                                                       "precision"};
    for (const auto& p : info.params) {
        const bool want = expected_needs_stop.count(p.name) > 0;
        CHECK(p.needs_stop == want);
    }

    const std::string meta = makeMetaJson(4, 4, 3, "rgb", "[0.0, 0.0, 0.0]", "[1.0, 1.0, 1.0]",
                                          R"(["", "cat", "dog"])", 2);
    const fs::path model_dir_a = root / fs::u8path("复用测试_模型A");
    const fs::path model_dir_b = root / fs::u8path("复用测试_模型B");
    const std::string onnx_a = writeModelDir(model_dir_a, meta);
    const std::string onnx_b = writeModelDir(model_dir_b, meta);

    // 3 个候选得分：sigmoid(2.0)≈0.8808, sigmoid(0.5)≈0.6225, sigmoid(-0.5)≈0.3775。
    setFakeShape(1, 3, 4, 4, 3, 3);
    g_fake.next_outputs[0].data = {
        0.5f, 0.5f, 0.2f, 0.2f, 0.5f, 0.5f, 0.2f, 0.2f, 0.5f, 0.5f, 0.2f, 0.2f,
    };
    g_fake.next_outputs[1].data = {
        -10.0f, 2.0f, -10.0f, -10.0f, 0.5f, -10.0f, -10.0f, -10.0f, -0.5f,
    };
    const oi::Image img = oi::Image::allocate(8, 8, 3, oi::PixelDepth::kU8);
    auto runCount = [&](oi::Flow& f) -> std::int64_t {
        oi::Context ctx;
        ctx.set("input.image", img);
        if (!f.run(ctx).ok()) return -1;
        const auto* c = ctx.get<std::int64_t>("det.count");
        return c != nullptr ? *c : -1;
    };

    const std::string base_params = "\"model_path\": \"" + jsonEscape(onnx_a) +
                                    "\", \"score_threshold\": 0.5, \"max_detections\": 1";
    g_load_calls = 0;
    std::unique_ptr<oi::Flow> flow;
    CHECK(oi::Flow::fromJson(makeDetectFlowJson(base_params), reg, &flow).ok());
    CHECK(g_load_calls.load() == 1);
    CHECK(flow && runCount(*flow) == 1);

    // 删掉 model.json，确认复用路径不会重读 model.json。
    std::error_code ec;
    fs::remove(model_dir_a / "model.json", ec);

    // 2. 循环注册表里每个非 needs_stop 参数，改值后加载次数必须是 0，且不触碰后端任何查询方法。
    for (const auto& p : info.params) {
        if (p.needs_stop) continue;
        std::string changed = "\"model_path\": \"" + jsonEscape(onnx_a) + "\"";
        if (p.name == "score_threshold") {
            changed += ", \"score_threshold\": 0.2, \"max_detections\": 1";
        } else if (p.name == "max_detections") {
            changed += ", \"score_threshold\": 0.5, \"max_detections\": 0";
        } else {
            // 若将来新加非 needs_stop 参数而测试未覆盖，这里直接失败提醒补测。
            CHECK(false);
        }
        g_load_calls = 0;
        g_inputs_calls = 0;
        g_outputs_calls = 0;
        std::unique_ptr<oi::Flow> next;
        CHECK(oi::Flow::fromJson(makeDetectFlowJson(changed), reg, &next, "", flow.get()).ok());
        CHECK(g_load_calls.load() == 0);
        CHECK(g_inputs_calls.load() == 0);
        CHECK(g_outputs_calls.load() == 0);
        CHECK(next != nullptr);
    }

    // 3. 验证改非 needs_stop 参数后结果生效：max_detections=0 按 meta.max_detections=2
    // 重算（不抄旧值 1）。
    g_load_calls = 0;
    std::unique_ptr<oi::Flow> next_max0;
    CHECK(oi::Flow::fromJson(
              makeDetectFlowJson("\"model_path\": \"" + jsonEscape(onnx_a) +
                                 "\", \"score_threshold\": 0.2, \"max_detections\": 0"),
              reg, &next_max0, "", flow.get())
              .ok());
    CHECK(g_load_calls.load() == 0);
    CHECK(next_max0 && runCount(*next_max0) == 2);

    // score_threshold 调高到 0.9 -> 0 个；调到 0.2 且 max_detections=3 -> 3 个。
    g_load_calls = 0;
    std::unique_ptr<oi::Flow> next_hi;
    CHECK(oi::Flow::fromJson(
              makeDetectFlowJson("\"model_path\": \"" + jsonEscape(onnx_a) +
                                 "\", \"score_threshold\": 0.9, \"max_detections\": 3"),
              reg, &next_hi, "", flow.get())
              .ok());
    CHECK(g_load_calls.load() == 0);
    CHECK(next_hi && runCount(*next_hi) == 0);

    g_load_calls = 0;
    std::unique_ptr<oi::Flow> next_lo;
    CHECK(oi::Flow::fromJson(
              makeDetectFlowJson("\"model_path\": \"" + jsonEscape(onnx_a) +
                                 "\", \"score_threshold\": 0.2, \"max_detections\": 3"),
              reg, &next_lo, "", flow.get())
              .ok());
    CHECK(g_load_calls.load() == 0);
    CHECK(next_lo && runCount(*next_lo) == 3);

    // 恢复 model.json 供后续重新加载测试使用。
    std::ofstream(model_dir_a / "model.json", std::ios::binary) << meta;

    // 4. 改每一个带 needs_stop 的参数都照旧重新加载。
    for (const auto& p : info.params) {
        if (!p.needs_stop) continue;
        std::string changed = "\"model_path\": \"" +
                              jsonEscape(p.name == "model_path" ? onnx_b : onnx_a) +
                              "\", \"score_threshold\": 0.5, \"max_detections\": 1";
        if (p.name == "backend") changed += ", \"backend\": \"infer.fake_detect\"";
        if (p.name == "device") changed += ", \"device\": \"cpu\"";
        if (p.name == "precision") changed += ", \"precision\": \"fp16\"";
        g_load_calls = 0;
        std::unique_ptr<oi::Flow> reloaded;
        CHECK(oi::Flow::fromJson(makeDetectFlowJson(changed), reg, &reloaded, "", flow.get()).ok());
        CHECK(g_load_calls.load() == 1);
    }

    // 5. 生命周期独立：先放掉旧实例，新实例照样能跑；再反过来先放掉新实例，旧实例照样能跑。
    {
        std::unique_ptr<oi::Flow> f_old;
        CHECK(oi::Flow::fromJson(makeDetectFlowJson(base_params), reg, &f_old).ok());
        g_load_calls = 0;
        std::unique_ptr<oi::Flow> f_new;
        CHECK(oi::Flow::fromJson(
                  makeDetectFlowJson("\"model_path\": \"" + jsonEscape(onnx_a) +
                                     "\", \"score_threshold\": 0.2, \"max_detections\": 3"),
                  reg, &f_new, "", f_old.get())
                  .ok());
        CHECK(g_load_calls.load() == 0);
        f_old.reset();
        CHECK(runCount(*f_new) == 3);
    }
    {
        std::unique_ptr<oi::Flow> f_old;
        CHECK(oi::Flow::fromJson(makeDetectFlowJson(base_params), reg, &f_old).ok());
        g_load_calls = 0;
        std::unique_ptr<oi::Flow> f_new;
        CHECK(oi::Flow::fromJson(makeDetectFlowJson("\"model_path\": \"" + jsonEscape(onnx_a) +
                                                    "\", \"score_threshold\": 0.9"),
                                 reg, &f_new, "", f_old.get())
                  .ok());
        CHECK(g_load_calls.load() == 0);
        f_new.reset();
        CHECK(runCount(*f_old) == 1);
    }

    // 6. 旧实例 init() 失败时不共用。
    {
        auto failed_op = reg.create("detect.rf_detr");
        CHECK(failed_op != nullptr);
        failed_op->setHost({&reg, nullptr});
        CHECK(!failed_op->init({{"model_path", onnx_a}, {"score_threshold", 2.0}}).ok());

        g_load_calls = 0;
        auto fresh_op = reg.create("detect.rf_detr");
        fresh_op->setHost({&reg, failed_op.get()});
        CHECK(fresh_op->init({{"model_path", onnx_a}, {"score_threshold", 0.5}}).ok());
        CHECK(g_load_calls.load() == 1);
    }

    // 7. 并发安全（TSan）：旧实例在一线程一直 run()，另一线程连着建 200 个新实例再放掉。
    {
        std::unique_ptr<oi::Flow> running_flow;
        CHECK(oi::Flow::fromJson(makeDetectFlowJson(base_params), reg, &running_flow).ok());
        g_load_calls = 0;
        g_inputs_calls = 0;
        g_outputs_calls = 0;

        std::atomic<bool> stop_worker{false};
        std::atomic<bool> worker_ok{true};
        std::atomic<int> runs{0};
        std::thread worker([&] {
            while (!stop_worker.load(std::memory_order_acquire) ||
                   runs.load(std::memory_order_relaxed) < 10) {
                if (runCount(*running_flow) != 1) {
                    worker_ok.store(false, std::memory_order_relaxed);
                }
                runs.fetch_add(1, std::memory_order_relaxed);
            }
        });

        for (int i = 0; i < 200; ++i) {
            const double thr = 0.1 + static_cast<double>(i % 8) * 0.1;
            const std::string p = "\"model_path\": \"" + jsonEscape(onnx_a) +
                                  "\", \"score_threshold\": " + std::to_string(thr) +
                                  ", \"max_detections\": " + std::to_string(i % 4);
            std::unique_ptr<oi::Flow> tmp;
            CHECK(
                oi::Flow::fromJson(makeDetectFlowJson(p), reg, &tmp, "", running_flow.get()).ok());
            tmp.reset();
        }
        stop_worker.store(true, std::memory_order_release);
        worker.join();
        CHECK(worker_ok.load());
        CHECK(runs.load() >= 10);
        CHECK(g_load_calls.load() == 0);
        CHECK(g_inputs_calls.load() == 0);
        CHECK(g_outputs_calls.load() == 0);
    }
}

}  // namespace

int main() {
    oi::Registry reg;
    oi::PluginLoader loader;
    const oi::Status load = loader.load(OI_DETECT_RF_DETR_PLUGIN_PATH, reg);
    if (!load.ok()) std::cerr << "failed to load plugin: " << load.message() << "\n";
    CHECK(load.ok());
    if (!load.ok()) return g_failures;

    CHECK(reg.addBackend(&makeFakeBackend).ok());

    std::random_device rd;
    const std::uint64_t nonce =
        (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd()) ^
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path root =
        fs::temp_directory_path() / fs::u8path("oi_检测算子测试_" + std::to_string(nonce));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);

    testInfo(reg);
    testDeviceAndPrecisionForwarding(reg, root);
    testPreprocessNoResize(reg, root);
    testPreprocessResize(reg, root);
    testDecodeAndRepeatability(reg, root);
    testInitAndRunErrors(reg, root);
    testSegmentModelHint(reg, root);
    testDFineModelNoEmptySlots(reg, root);
    testModelReuseAndNeedsStop(reg, root);

    fs::remove_all(root, ec);
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
