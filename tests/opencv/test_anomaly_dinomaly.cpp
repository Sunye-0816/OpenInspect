// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// anomaly.dinomaly 插件测试：使用假推理后端（无需真实模型）验证预处理、输出解析、
// 阈值判定、热力图独立性、许可证闸门与各类 init/run 错误处理。退出码 = 失败的检查数。
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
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

// ---------- 假推理后端 ----------

struct FakeConfig {
    std::vector<oi::TensorDesc> inputs;
    std::vector<oi::TensorDesc> outputs;
    std::vector<oi::Tensor> next_outputs;
    oi::ModelSpec last_spec;
    oi::Status next_load_status = oi::Status::Ok();
    oi::Tensor last_input;
    const float* last_input_ptr = nullptr;
    int infer_calls = 0;
};

FakeConfig g_fake;
std::atomic<int> g_load_calls{0};
std::atomic<int> g_inputs_calls{0};
std::atomic<int> g_outputs_calls{0};

class FakeAnomalyBackend : public oi::IInferenceBackend {
public:
    oi::BackendInfo info() const override {
        oi::BackendInfo i;
        i.name = "infer.fake_anomaly";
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
    return std::make_unique<FakeAnomalyBackend>();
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

std::string makeMetaJson(int w, int h, int ch = 3, const std::string& color = "rgb",
                         const std::string& mean_json = "[0.0, 0.0, 0.0]",
                         const std::string& std_json = "[1.0, 1.0, 1.0]",
                         const std::string& task = "anomaly",
                         const std::string& arch = "dinomaly-small",
                         const std::string& license = "Apache-2.0",
                         const std::string& classes_json = "[]") {
    return "{\n"
           "  \"schema_version\": 2,\n"
           "  \"name\": \"test-dinomaly\",\n"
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
           "  \"max_detections\": 0,\n"
           "  \"onnx_opset\": 17\n"
           "}\n";
}

void setFakeDinomaly(int batch, int ch, int in_h, int in_w, int map_h, int map_w, float score,
                     const std::vector<float>& map_vals, bool shuffle_with_extras = false) {
    g_fake = FakeConfig{};
    g_fake.inputs = {{"input", {batch, ch, in_h, in_w}}};

    const oi::TensorDesc score_desc{"pred_score", {batch}};
    const oi::TensorDesc label_desc{"pred_label", {batch}};
    const oi::TensorDesc map_desc{"anomaly_map", {batch, 1, map_h, map_w}};
    const oi::TensorDesc mask_desc{"pred_mask", {batch, 1, map_h, map_w}};

    const std::int64_t rt_h = map_h > 0 ? map_h : 2;
    const std::int64_t rt_w = map_w > 0 ? map_w : 2;
    oi::Tensor score_t{"pred_score", {1}, {score}};
    oi::Tensor label_t{"pred_label", {1}, {score > 0.5f ? 1.0f : 0.0f}};
    oi::Tensor map_t{"anomaly_map", {1, 1, rt_h, rt_w}, map_vals};
    oi::Tensor mask_t{
        "pred_mask",
        {1, 1, rt_h, rt_w},
        std::vector<float>(static_cast<std::size_t>(rt_h * rt_w), 0.0f),
    };

    if (shuffle_with_extras) {
        g_fake.outputs = {mask_desc, map_desc, label_desc, score_desc};
        g_fake.next_outputs = {mask_t, map_t, label_t, score_t};
    } else {
        g_fake.outputs = {score_desc, label_desc, map_desc, mask_desc};
        g_fake.next_outputs = {score_t, label_t, map_t, mask_t};
    }
}

std::unique_ptr<oi::IOperator> createAndInit(const oi::Registry& reg, const oi::Params& params,
                                             oi::Status* out_status, bool set_host = true) {
    auto op = reg.create("anomaly.dinomaly");
    if (!op) {
        *out_status = {oi::StatusCode::kNotFound, "anomaly.dinomaly not registered"};
        return nullptr;
    }
    if (set_host) op->setHost({&reg});
    *out_status = op->init(params);
    return op;
}

// ---------- 测试用例 ----------

void testInfo(const oi::Registry& reg) {
    auto op = reg.create("anomaly.dinomaly");
    CHECK(op != nullptr);
    if (!op) return;
    const oi::OperatorInfo info = op->info();
    CHECK(info.name == "anomaly.dinomaly");
    CHECK(info.label == "缺陷检测");
    CHECK(info.version == "0.3.0");
    CHECK(info.license == "Apache-2.0 AND Zlib");
    CHECK(contains(info.summary, "PatchCore"));
    CHECK(contains(info.summary, "0.5"));
    CHECK(contains(info.summary, "heatmap"));
    CHECK(info.inputs.size() == 1 && info.inputs[0].name == "image" &&
          info.inputs[0].type == "Image");
    CHECK(info.outputs.size() == 3 && info.outputs[0].name == "result" &&
          info.outputs[0].type == "AnomalyResult" && info.outputs[1].name == "score" &&
          info.outputs[1].type == "double" && info.outputs[2].name == "measurements" &&
          info.outputs[2].type == "std::vector<Measurement>");
    CHECK(info.params.size() == 5);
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
    const std::string onnx = writeModelDir(root / fs::u8path("设备与精度参数"), makeMetaJson(4, 4));

    // 默认不写 device / precision 时，原样传入 "auto" 与 "fp32"。
    {
        setFakeDinomaly(1, 3, 4, 4, 4, 4, 0.2f, std::vector<float>(16, 0.1f));
        oi::Status st;
        auto op = createAndInit(reg, {{"model_path", onnx}}, &st);
        CHECK(st.ok());
        CHECK(g_fake.last_spec.device == "auto");
        CHECK(g_fake.last_spec.precision == "fp32");
    }

    // 显式指定 device / precision 时，原样填入 ModelSpec。
    {
        setFakeDinomaly(1, 3, 4, 4, 4, 4, 0.2f, std::vector<float>(16, 0.1f));
        oi::Status st;
        auto op = createAndInit(reg,
                                {{"model_path", onnx},
                                 {"device", std::string("gpu:1")},
                                 {"precision", std::string("fp16")}},
                                &st);
        CHECK(st.ok());
        CHECK(g_fake.last_spec.device == "gpu:1");
        CHECK(g_fake.last_spec.precision == "fp16");
    }

    // 非字符串类型报错。
    {
        setFakeDinomaly(1, 3, 4, 4, 4, 4, 0.2f, std::vector<float>(16, 0.1f));
        oi::Status st;
        createAndInit(reg, {{"model_path", onnx}, {"device", std::int64_t{0}}}, &st);
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
        createAndInit(reg, {{"model_path", onnx}, {"precision", std::int64_t{16}}}, &st);
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
    }

    // 后端不支持指定的 device 或 precision 时，init() 透传后端返回的错误。
    {
        setFakeDinomaly(1, 3, 4, 4, 4, 4, 0.2f, std::vector<float>(16, 0.1f));
        g_fake.next_load_status = {oi::StatusCode::kUnavailable, "GPU device unavailable"};
        oi::Status st;
        createAndInit(reg, {{"model_path", onnx}, {"device", std::string("gpu")}}, &st);
        CHECK(st.code() == oi::StatusCode::kUnavailable && contains(st.message(), "GPU"));
        CHECK(g_fake.last_spec.device == "gpu");
    }
    {
        setFakeDinomaly(1, 3, 4, 4, 4, 4, 0.2f, std::vector<float>(16, 0.1f));
        g_fake.next_load_status = {oi::StatusCode::kInvalidArgument, "unsupported precision int8"};
        oi::Status st;
        createAndInit(reg, {{"model_path", onnx}, {"precision", std::string("int8")}}, &st);
        CHECK(st.code() == oi::StatusCode::kInvalidArgument && contains(st.message(), "int8"));
        CHECK(g_fake.last_spec.precision == "int8");
    }
}

void testPreprocessNoResizeAndResize(const oi::Registry& reg, const fs::path& root) {
    // 1. 不缩放的小图（2x2）：核对假后端收到的是 RGB、0~1、没有再减 ImageNet 均值除方差。
    {
        const std::string onnx =
            writeModelDir(root / fs::u8path("预处理_不缩放"), makeMetaJson(2, 2));
        setFakeDinomaly(1, 3, 2, 2, 2, 2, 0.25f, {0.1f, 0.2f, 0.3f, 0.4f});

        oi::Status st;
        auto op = createAndInit(reg, {{"model_path", onnx}}, &st);
        CHECK(st.ok());
        if (!st.ok()) return;

        oi::Image bgr = oi::Image::allocate(2, 2, 3, oi::PixelDepth::kU8);
        // BGR 像素：(0,0)=(51,102,153), (1,0)=(255,0,51), (0,1)=(0,255,102), (1,1)=(102,51,255)
        const std::uint8_t px[12] = {51, 102, 153, 255, 0, 51, 0, 255, 102, 102, 51, 255};
        for (int i = 0; i < 12; ++i) bgr.data[i] = px[i];

        oi::Context ctx;
        ctx.set("in.image", bgr);
        CHECK(op->run(ctx, {"in.image"}, {"an.result", "an.score", "an.measurements"}).ok());
        CHECK((g_fake.last_input.shape == std::vector<std::int64_t>{1, 3, 2, 2}));
        CHECK(g_fake.last_input.data.size() == 12);
        for (int p = 0; p < 4; ++p) {
            const float want_rgb[3] = {px[p * 3 + 2] / 255.0f, px[p * 3 + 1] / 255.0f,
                                       px[p * 3 + 0] / 255.0f};
            for (int c = 0; c < 3; ++c) {
                CHECK(near(g_fake.last_input.data[static_cast<std::size_t>(c) * 4 + p], want_rgb[c],
                           1e-6));
            }
        }
    }

    // 2. 缩放（5x3 BGR -> 4x4 RGB，同时测动态 batch = -1），核对与 cv::resize(INTER_LINEAR) 一致。
    {
        const std::string onnx =
            writeModelDir(root / fs::u8path("预处理_缩放"), makeMetaJson(4, 4));
        setFakeDinomaly(-1, 3, 4, 4, 4, 4, 0.1f, std::vector<float>(16, 0.05f));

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
        CHECK(op->run(ctx, {"in.image"}, {"an.result", "an.score", "an.measurements"}).ok());
        CHECK(g_fake.last_input.data.size() == 3 * 16);
        for (int c = 0; c < 3; ++c) {
            for (int y = 0; y < 4; ++y) {
                for (int x = 0; x < 4; ++x) {
                    const float want = resized.at<cv::Vec3f>(y, x)[c];
                    const std::size_t idx =
                        static_cast<std::size_t>(c) * 16 + static_cast<std::size_t>(y) * 4 + x;
                    CHECK(near(g_fake.last_input.data[idx], want, 1e-6));
                }
            }
        }
    }
}

void testOutputsVerdictOrderAndHeatmapImmutability(const oi::Registry& reg, const fs::path& root) {
    // 1. 输出顺序打乱且包含 pred_label / pred_mask，同时测动态热力图维度 (-1, -1)。
    const std::string onnx = writeModelDir(root / fs::u8path("输出与判定"), makeMetaJson(4, 4));
    const std::vector<float> map1 = {0.10f, 0.20f, 0.30f, 0.40f, 0.55f, 0.85f};
    setFakeDinomaly(-1, 3, 4, 4, -1, -1, 0.5f, map1, /*shuffle_with_extras=*/true);
    // 动态 h=2, w=3（运行时由后端填充）。
    g_fake.next_outputs[1].shape = {1, 1, 2, 3};
    g_fake.next_outputs[0].shape = {1, 1, 2, 3};
    g_fake.next_outputs[0].data.assign(6, 0.0f);

    oi::Status st;
    auto op = createAndInit(reg, {{"model_path", onnx}}, &st);
    CHECK(st.ok());
    if (!st.ok()) return;

    oi::Image img = oi::Image::allocate(4, 4, 3, oi::PixelDepth::kU8);
    oi::Context ctx1;
    ctx1.set("in.image", img);
    CHECK(op->run(ctx1, {"in.image"}, {"an.result", "an.score", "an.measurements"}).ok());
    const float* first_in_ptr = g_fake.last_input_ptr;

    const auto* res1 = ctx1.get<oi::AnomalyResult>("an.result");
    const auto* score1 = ctx1.get<double>("an.score");
    const auto* meas1 = ctx1.get<std::vector<oi::Measurement>>("an.measurements");
    CHECK(res1 != nullptr && score1 != nullptr && meas1 != nullptr);
    if (res1 != nullptr && score1 != nullptr && meas1 != nullptr) {
        // 分数恰好等于默认阈值 0.5 必须判 PASS。
        CHECK(near(res1->score, 0.5, 1e-6));
        CHECK(near(*score1, 0.5, 1e-6));
        CHECK(res1->heatmap.width == 3 && res1->heatmap.height == 2 &&
              res1->heatmap.channels == 1 && res1->heatmap.depth == oi::PixelDepth::kF32);
        for (int y = 0; y < 2; ++y) {
            const auto* row = reinterpret_cast<const float*>(
                res1->heatmap.data.get() + static_cast<std::size_t>(y) * res1->heatmap.stride);
            for (int x = 0; x < 3; ++x) {
                CHECK(near(row[x], map1[static_cast<std::size_t>(y) * 3 + x], 1e-6));
            }
        }
        CHECK(meas1->size() == 1);
        if (meas1->size() == 1) {
            const auto& m = (*meas1)[0];
            CHECK(m.name == "anomaly_score");
            CHECK(near(m.value, 0.5, 1e-6));
            CHECK(m.unit.empty());
            CHECK(m.lower == 0.0 && near(m.upper, 0.5, 1e-12));
            CHECK(m.verdict == oi::Verdict::kPass);
        }
    }

    // 2. 同一实例连续运行第二次（输入相同、后端返回相同值），结果完全一致且复用输入张量缓冲。
    oi::Context ctx_repeat;
    ctx_repeat.set("in.image", img);
    CHECK(op->run(ctx_repeat, {"in.image"}, {"an.result", "an.score", "an.measurements"}).ok());
    CHECK(g_fake.last_input_ptr == first_in_ptr);
    const auto* res_rep = ctx_repeat.get<oi::AnomalyResult>("an.result");
    const auto* score_rep = ctx_repeat.get<double>("an.score");
    CHECK(res1 != nullptr && res_rep != nullptr && score_rep != nullptr);
    if (res1 != nullptr && res_rep != nullptr && score_rep != nullptr) {
        CHECK(res_rep->score == res1->score && *score_rep == 0.5);
        CHECK(res_rep->heatmap.data.get() != res1->heatmap.data.get());
        for (int y = 0; y < 2; ++y) {
            const auto* row = reinterpret_cast<const float*>(res_rep->heatmap.data.get() +
                                                             static_cast<std::size_t>(y) *
                                                                 res_rep->heatmap.stride);
            for (int x = 0; x < 3; ++x) {
                CHECK(near(row[x], map1[static_cast<std::size_t>(y) * 3 + x], 1e-6));
            }
        }
    }

    // 3. 修改假后端输出（稍高于 0.5 的分数和全新热力图），确认判定变 FAIL 且第一次热力图不被改写。
    const std::vector<float> map2 = {0.91f, 0.82f, 0.73f, 0.64f, 0.55f, 0.46f};
    g_fake.next_outputs[3].data = {0.5001f};
    g_fake.next_outputs[1].data = map2;

    oi::Context ctx2;
    ctx2.set("in.image", img);
    CHECK(op->run(ctx2, {"in.image"}, {"an.result", "an.score", "an.measurements"}).ok());
    const auto* res2 = ctx2.get<oi::AnomalyResult>("an.result");
    const auto* meas2 = ctx2.get<std::vector<oi::Measurement>>("an.measurements");
    CHECK(res2 != nullptr && meas2 != nullptr && meas2->size() == 1);
    if (res2 != nullptr && meas2 != nullptr && meas2->size() == 1) {
        CHECK((*meas2)[0].verdict == oi::Verdict::kFail);
        for (int y = 0; y < 2; ++y) {
            const auto* row2 = reinterpret_cast<const float*>(
                res2->heatmap.data.get() + static_cast<std::size_t>(y) * res2->heatmap.stride);
            for (int x = 0; x < 3; ++x) {
                CHECK(near(row2[x], map2[static_cast<std::size_t>(y) * 3 + x], 1e-6));
            }
        }
    }
    // 回头再查第一次 run() 拿到的热力图，内容必须原封不动。
    if (res1 != nullptr) {
        for (int y = 0; y < 2; ++y) {
            const auto* row1 = reinterpret_cast<const float*>(
                res1->heatmap.data.get() + static_cast<std::size_t>(y) * res1->heatmap.stride);
            for (int x = 0; x < 3; ++x) {
                CHECK(near(row1[x], map1[static_cast<std::size_t>(y) * 3 + x], 1e-6));
            }
        }
    }

    // 4. 改 threshold 参数：0.3 下 0.4 判 FAIL，0.8 下 0.4 判 PASS，1.0 合法。
    setFakeDinomaly(1, 3, 4, 4, 2, 2, 0.4f, {0.1f, 0.2f, 0.3f, 0.4f});
    {
        auto op_low = createAndInit(reg, {{"model_path", onnx}, {"threshold", 0.3}}, &st);
        CHECK(st.ok());
        if (st.ok()) {
            oi::Context c;
            c.set("in.image", img);
            CHECK(op_low->run(c, {"in.image"}, {"r", "s", "m"}).ok());
            const auto* m = c.get<std::vector<oi::Measurement>>("m");
            CHECK(m != nullptr && m->size() == 1 && (*m)[0].verdict == oi::Verdict::kFail &&
                  near((*m)[0].upper, 0.3, 1e-12));
        }
    }
    {
        auto op_high = createAndInit(reg, {{"model_path", onnx}, {"threshold", 0.8}}, &st);
        CHECK(st.ok());
        if (st.ok()) {
            oi::Context c;
            c.set("in.image", img);
            CHECK(op_high->run(c, {"in.image"}, {"r", "s", "m"}).ok());
            const auto* m = c.get<std::vector<oi::Measurement>>("m");
            CHECK(m != nullptr && m->size() == 1 && (*m)[0].verdict == oi::Verdict::kPass &&
                  near((*m)[0].upper, 0.8, 1e-12));
        }
    }
    {
        auto op_one = createAndInit(reg, {{"model_path", onnx}, {"threshold", 1.0}}, &st);
        CHECK(st.ok());
    }
}

void testInitAndRunErrors(const oi::Registry& reg, const fs::path& root) {
    const std::string good_onnx = writeModelDir(root / fs::u8path("错误_正常"), makeMetaJson(4, 4));
    oi::Status st;

    // 缺 model_path。
    setFakeDinomaly(1, 3, 4, 4, 4, 4, 0.2f, std::vector<float>(16, 0.1f));
    createAndInit(reg, {}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    // model.json 不存在 -> kNotFound。
    const std::string no_meta =
        writeModelDir(root / fs::u8path("错误_无元数据"), "", /*write_meta=*/false);
    createAndInit(reg, {{"model_path", no_meta}}, &st);
    CHECK(st.code() == oi::StatusCode::kNotFound);

    // task 不是 anomaly。
    const std::string det_onnx = writeModelDir(
        root / fs::u8path("错误_任务"), makeMetaJson(4, 4, 3, "rgb", "[0,0,0]", "[1,1,1]", "detect",
                                                     "dinomaly-small", "Apache-2.0", R"(["obj"])"));
    createAndInit(reg, {{"model_path", det_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    // patchcore-small 同样受支持，能正常初始化并推理。
    {
        const std::string pc_onnx = writeModelDir(
            root / fs::u8path("正常_patchcore"),
            makeMetaJson(4, 4, 3, "rgb", "[0,0,0]", "[1,1,1]", "anomaly", "patchcore-small"));
        setFakeDinomaly(1, 3, 4, 4, 2, 2, 0.72f, {0.1f, 0.2f, 0.7f, 0.8f});
        auto pc_op = createAndInit(reg, {{"model_path", pc_onnx}}, &st);
        CHECK(st.ok());
        if (st.ok()) {
            oi::Context pc_ctx;
            pc_ctx.set("in.image", oi::Image::allocate(4, 4, 3, oi::PixelDepth::kU8));
            CHECK(pc_op->run(pc_ctx, {"in.image"}, {"r", "s", "m"}).ok());
            const auto* s = pc_ctx.get<double>("s");
            const auto* m = pc_ctx.get<std::vector<oi::Measurement>>("m");
            CHECK(s != nullptr && near(*s, 0.72, 1e-6));
            CHECK(m != nullptr && m->size() == 1 && (*m)[0].verdict == oi::Verdict::kFail);
        }
    }

    // architecture 不以 dinomaly- 或 patchcore- 开头，或缺少后缀时报错并列出两种前缀。
    const std::string bad_arch = writeModelDir(
        root / fs::u8path("错误_结构1"),
        makeMetaJson(4, 4, 3, "rgb", "[0,0,0]", "[1,1,1]", "anomaly", "efficientad-small"));
    createAndInit(reg, {{"model_path", bad_arch}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument && contains(st.message(), "dinomaly-") &&
          contains(st.message(), "patchcore-"));

    const std::string empty_suffix =
        writeModelDir(root / fs::u8path("错误_结构2"),
                      makeMetaJson(4, 4, 3, "rgb", "[0,0,0]", "[1,1,1]", "anomaly", "dinomaly-"));
    createAndInit(reg, {{"model_path", empty_suffix}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument && contains(st.message(), "dinomaly-") &&
          contains(st.message(), "patchcore-"));

    const std::string empty_pc_suffix =
        writeModelDir(root / fs::u8path("错误_结构3"),
                      makeMetaJson(4, 4, 3, "rgb", "[0,0,0]", "[1,1,1]", "anomaly", "patchcore-"));
    createAndInit(reg, {{"model_path", empty_pc_suffix}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument && contains(st.message(), "dinomaly-") &&
          contains(st.message(), "patchcore-"));

    // 许可证被拒 -> kPermissionDenied。
    const std::string agpl_onnx = writeModelDir(
        root / fs::u8path("错误_许可"), makeMetaJson(4, 4, 3, "rgb", "[0,0,0]", "[1,1,1]",
                                                     "anomaly", "dinomaly-small", "AGPL-3.0-only"));
    createAndInit(reg, {{"model_path", agpl_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kPermissionDenied);

    // 未调用 setHost -> kFailedPrecondition。
    setFakeDinomaly(1, 3, 4, 4, 4, 4, 0.2f, std::vector<float>(16, 0.1f));
    createAndInit(reg, {{"model_path", good_onnx}}, &st, /*set_host=*/false);
    CHECK(st.code() == oi::StatusCode::kFailedPrecondition);

    // 后端名不存在 -> kNotFound。
    createAndInit(reg, {{"model_path", good_onnx}, {"backend", std::string("infer.nope")}}, &st);
    CHECK(st.code() == oi::StatusCode::kNotFound);

    // threshold 为 0、负数、大于 1 或 NaN 均报错。
    createAndInit(reg, {{"model_path", good_onnx}, {"threshold", 0.0}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);
    createAndInit(reg, {{"model_path", good_onnx}, {"threshold", -0.1}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);
    createAndInit(reg, {{"model_path", good_onnx}, {"threshold", 1.01}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);
    createAndInit(
        reg, {{"model_path", good_onnx}, {"threshold", std::numeric_limits<double>::quiet_NaN()}},
        &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    // 输入形状与 model.json 不符。
    setFakeDinomaly(1, 3, 8, 8, 8, 8, 0.2f, std::vector<float>(64, 0.1f));
    createAndInit(reg, {{"model_path", good_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    // 缺 pred_score（错误信息应列出实际输出名）。
    setFakeDinomaly(1, 3, 4, 4, 4, 4, 0.2f, std::vector<float>(16, 0.1f));
    g_fake.outputs = {{"anomaly_map", {1, 1, 4, 4}}, {"other_out", {1}}};
    createAndInit(reg, {{"model_path", good_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument && contains(st.message(), "other_out"));

    // 缺 anomaly_map。
    setFakeDinomaly(1, 3, 4, 4, 4, 4, 0.2f, std::vector<float>(16, 0.1f));
    g_fake.outputs = {{"pred_score", {1}}, {"extra_only", {1, 1, 4, 4}}};
    createAndInit(reg, {{"model_path", good_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument && contains(st.message(), "extra_only"));

    // anomaly_map 不是 4 维或第 2 维不是 1。
    setFakeDinomaly(1, 3, 4, 4, 4, 4, 0.2f, std::vector<float>(16, 0.1f));
    g_fake.outputs = {{"pred_score", {1}}, {"anomaly_map", {1, 4, 4}}};
    createAndInit(reg, {{"model_path", good_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    setFakeDinomaly(1, 3, 4, 4, 4, 4, 0.2f, std::vector<float>(16, 0.1f));
    g_fake.outputs = {{"pred_score", {1}}, {"anomaly_map", {1, 3, 4, 4}}};
    createAndInit(reg, {{"model_path", good_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    // pred_score 不是 1 维。
    setFakeDinomaly(1, 3, 4, 4, 4, 4, 0.2f, std::vector<float>(16, 0.1f));
    g_fake.outputs = {{"pred_score", {1, 1}}, {"anomaly_map", {1, 1, 4, 4}}};
    createAndInit(reg, {{"model_path", good_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    // run() 错误：未初始化。
    auto uninit_op = reg.create("anomaly.dinomaly");
    CHECK(uninit_op != nullptr);
    if (uninit_op) {
        oi::Context c;
        c.set("in.image", oi::Image::allocate(4, 4, 3, oi::PixelDepth::kU8));
        CHECK(uninit_op->run(c, {"in.image"}, {"r", "s", "m"}).code() ==
              oi::StatusCode::kFailedPrecondition);
    }

    // run() 错误：空图、不支持的深度、NaN 分数、热力图 Inf、元素个数不对。
    setFakeDinomaly(1, 3, 4, 4, 2, 2, 0.2f, {0.1f, 0.2f, 0.3f, 0.4f});
    auto op = createAndInit(reg, {{"model_path", good_onnx}}, &st);
    CHECK(st.ok());
    if (!st.ok()) return;

    oi::Context c;
    c.set("in.image", oi::Image{});
    CHECK(op->run(c, {"in.image"}, {"r", "s", "m"}).code() == oi::StatusCode::kInvalidArgument);

    oi::Image bad_depth = oi::Image::allocate(4, 4, 3, oi::PixelDepth::kU8);
    bad_depth.depth = static_cast<oi::PixelDepth>(99);
    c.set("in.image", bad_depth);
    CHECK(op->run(c, {"in.image"}, {"r", "s", "m"}).code() == oi::StatusCode::kInvalidArgument);

    oi::Image ok_img = oi::Image::allocate(4, 4, 3, oi::PixelDepth::kU8);
    c.set("in.image", ok_img);

    // 分数是 NaN -> kInternal。
    g_fake.next_outputs[0].data = {std::numeric_limits<float>::quiet_NaN()};
    g_fake.next_outputs[2].data = {0.1f, 0.2f, 0.3f, 0.4f};
    CHECK(op->run(c, {"in.image"}, {"r", "s", "m"}).code() == oi::StatusCode::kInternal);

    // 热力图里有 +Inf -> kInternal。
    g_fake.next_outputs[0].data = {0.2f};
    g_fake.next_outputs[2].data = {0.1f, std::numeric_limits<float>::infinity(), 0.3f, 0.4f};
    CHECK(op->run(c, {"in.image"}, {"r", "s", "m"}).code() == oi::StatusCode::kInternal);

    // anomaly_map 元素个数不对（期望 4 个，实际返回 3 个）-> kInternal。
    g_fake.next_outputs[0].data = {0.2f};
    g_fake.next_outputs[2].data = {0.1f, 0.2f, 0.3f};
    CHECK(op->run(c, {"in.image"}, {"r", "s", "m"}).code() == oi::StatusCode::kInternal);

    // pred_score 元素个数不对（期望 1 个，实际返回 2 个）-> kInternal。
    g_fake.next_outputs[0].data = {0.2f, 0.3f};
    g_fake.next_outputs[2].data = {0.1f, 0.2f, 0.3f, 0.4f};
    CHECK(op->run(c, {"in.image"}, {"r", "s", "m"}).code() == oi::StatusCode::kInternal);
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

std::string makeAnomalyFlowJson(const std::string& params_json) {
    return "{\n"
           "  \"format\": \"openinspect.flow\",\n"
           "  \"version\": 1,\n"
           "  \"inputs\": [{\"name\": \"image\", \"type\": \"Image\"}],\n"
           "  \"nodes\": [{\n"
           "    \"id\": \"anom\",\n"
           "    \"op\": \"anomaly.dinomaly\",\n"
           "    \"params\": {" +
           params_json +
           "},\n"
           "    \"inputs\": {\"image\": \"input.image\"}\n"
           "  }],\n"
           "  \"outputs\": [\"anom.result\", \"anom.score\", \"anom.measurements\"]\n"
           "}\n";
}

void testModelReuseAndNeedsStop(const oi::Registry& reg, const fs::path& root) {
    // 1. 核对 needs_stop 标记。
    auto probe = reg.create("anomaly.dinomaly");
    CHECK(probe != nullptr);
    if (!probe) return;
    const oi::OperatorInfo info = probe->info();
    const std::set<std::string> expected_needs_stop = {"model_path", "backend", "device",
                                                       "precision"};
    for (const auto& p : info.params) {
        const bool want = expected_needs_stop.count(p.name) > 0;
        CHECK(p.needs_stop == want);
    }

    const std::string meta = makeMetaJson(4, 4);
    const fs::path model_dir_a = root / fs::u8path("复用测试_缺陷A");
    const fs::path model_dir_b = root / fs::u8path("复用测试_缺陷B");
    const std::string onnx_a = writeModelDir(model_dir_a, meta);
    const std::string onnx_b = writeModelDir(model_dir_b, meta);

    setFakeDinomaly(1, 3, 4, 4, 2, 2, 0.6f, {0.1f, 0.2f, 0.3f, 0.4f});
    const oi::Image img = oi::Image::allocate(4, 4, 3, oi::PixelDepth::kU8);
    auto runVerdict = [&](oi::Flow& f, double* upper = nullptr) -> oi::Verdict {
        oi::Context ctx;
        ctx.set("input.image", img);
        if (!f.run(ctx).ok()) return oi::Verdict::kUnknown;
        const auto* ms = ctx.get<std::vector<oi::Measurement>>("anom.measurements");
        if (ms == nullptr || ms->size() != 1) return oi::Verdict::kUnknown;
        if (upper != nullptr) *upper = ms->front().upper;
        return ms->front().verdict;
    };

    const std::string base_params =
        "\"model_path\": \"" + jsonEscape(onnx_a) + "\", \"threshold\": 0.5";
    g_load_calls = 0;
    std::unique_ptr<oi::Flow> flow;
    CHECK(oi::Flow::fromJson(makeAnomalyFlowJson(base_params), reg, &flow).ok());
    CHECK(g_load_calls.load() == 1);
    double upper = 0.0;
    CHECK(flow && runVerdict(*flow, &upper) == oi::Verdict::kFail && near(upper, 0.5));

    // 删掉 model.json，确认复用时不重读。
    std::error_code ec;
    fs::remove(model_dir_a / "model.json", ec);

    // 2. 循环注册表里每个非 needs_stop 参数，改值后加载次数必须是 0。
    for (const auto& p : info.params) {
        if (p.needs_stop) continue;
        std::string changed = "\"model_path\": \"" + jsonEscape(onnx_a) + "\"";
        if (p.name == "threshold") {
            changed += ", \"threshold\": 0.8";
        } else {
            CHECK(false);
        }
        g_load_calls = 0;
        g_inputs_calls = 0;
        g_outputs_calls = 0;
        std::unique_ptr<oi::Flow> next;
        CHECK(oi::Flow::fromJson(makeAnomalyFlowJson(changed), reg, &next, "", flow.get()).ok());
        CHECK(g_load_calls.load() == 0);
        CHECK(g_inputs_calls.load() == 0);
        CHECK(g_outputs_calls.load() == 0);
        double new_upper = 0.0;
        CHECK(next && runVerdict(*next, &new_upper) == oi::Verdict::kPass && near(new_upper, 0.8));
    }

    // 恢复 model.json 供重新加载测试。
    std::ofstream(model_dir_a / "model.json", std::ios::binary) << meta;

    // 3. 改每一个带 needs_stop 的参数都重新加载。
    for (const auto& p : info.params) {
        if (!p.needs_stop) continue;
        std::string changed = "\"model_path\": \"" +
                              jsonEscape(p.name == "model_path" ? onnx_b : onnx_a) +
                              "\", \"threshold\": 0.5";
        if (p.name == "backend") changed += ", \"backend\": \"infer.fake_anomaly\"";
        if (p.name == "device") changed += ", \"device\": \"cpu\"";
        if (p.name == "precision") changed += ", \"precision\": \"fp16\"";
        g_load_calls = 0;
        std::unique_ptr<oi::Flow> reloaded;
        CHECK(
            oi::Flow::fromJson(makeAnomalyFlowJson(changed), reg, &reloaded, "", flow.get()).ok());
        CHECK(g_load_calls.load() == 1);
    }

    // 4. 生命周期独立。
    {
        std::unique_ptr<oi::Flow> f_old;
        CHECK(oi::Flow::fromJson(makeAnomalyFlowJson(base_params), reg, &f_old).ok());
        g_load_calls = 0;
        std::unique_ptr<oi::Flow> f_new;
        CHECK(oi::Flow::fromJson(makeAnomalyFlowJson("\"model_path\": \"" + jsonEscape(onnx_a) +
                                                     "\", \"threshold\": 0.75"),
                                 reg, &f_new, "", f_old.get())
                  .ok());
        CHECK(g_load_calls.load() == 0);
        f_old.reset();
        CHECK(runVerdict(*f_new) == oi::Verdict::kPass);
    }
    {
        std::unique_ptr<oi::Flow> f_old;
        CHECK(oi::Flow::fromJson(makeAnomalyFlowJson(base_params), reg, &f_old).ok());
        g_load_calls = 0;
        std::unique_ptr<oi::Flow> f_new;
        CHECK(oi::Flow::fromJson(makeAnomalyFlowJson("\"model_path\": \"" + jsonEscape(onnx_a) +
                                                     "\", \"threshold\": 0.75"),
                                 reg, &f_new, "", f_old.get())
                  .ok());
        CHECK(g_load_calls.load() == 0);
        f_new.reset();
        CHECK(runVerdict(*f_old) == oi::Verdict::kFail);
    }

    // 5. 旧实例 init() 失败时不共用。
    {
        auto failed_op = reg.create("anomaly.dinomaly");
        failed_op->setHost({&reg, nullptr});
        CHECK(!failed_op->init({{"model_path", onnx_a}, {"threshold", 0.0}}).ok());

        g_load_calls = 0;
        auto fresh_op = reg.create("anomaly.dinomaly");
        fresh_op->setHost({&reg, failed_op.get()});
        CHECK(fresh_op->init({{"model_path", onnx_a}, {"threshold", 0.5}}).ok());
        CHECK(g_load_calls.load() == 1);
    }

    // 6. 并发安全（TSan）：旧实例在一线程一直 run()，另一线程连着建 200 个新实例再放掉。
    {
        std::unique_ptr<oi::Flow> running_flow;
        CHECK(oi::Flow::fromJson(makeAnomalyFlowJson(base_params), reg, &running_flow).ok());
        g_load_calls = 0;
        g_inputs_calls = 0;
        g_outputs_calls = 0;

        std::atomic<bool> stop_worker{false};
        std::atomic<bool> worker_ok{true};
        std::atomic<int> runs{0};
        std::thread worker([&] {
            while (!stop_worker.load(std::memory_order_acquire) ||
                   runs.load(std::memory_order_relaxed) < 10) {
                double u = 0.0;
                if (runVerdict(*running_flow, &u) != oi::Verdict::kFail || !near(u, 0.5)) {
                    worker_ok.store(false, std::memory_order_relaxed);
                }
                runs.fetch_add(1, std::memory_order_relaxed);
            }
        });

        for (int i = 0; i < 200; ++i) {
            const double thr = 0.1 + static_cast<double>(i % 9) * 0.1;
            const std::string p = "\"model_path\": \"" + jsonEscape(onnx_a) +
                                  "\", \"threshold\": " + std::to_string(thr);
            std::unique_ptr<oi::Flow> tmp;
            CHECK(
                oi::Flow::fromJson(makeAnomalyFlowJson(p), reg, &tmp, "", running_flow.get()).ok());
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
    const oi::Status load = loader.load(OI_ANOMALY_DINOMALY_PLUGIN_PATH, reg);
    if (!load.ok()) std::cerr << "failed to load plugin: " << load.message() << "\n";
    CHECK(load.ok());
    if (!load.ok()) return g_failures;

    CHECK(reg.addBackend(&makeFakeBackend).ok());

    std::random_device rd;
    const std::uint64_t nonce =
        (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd()) ^
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path root =
        fs::temp_directory_path() / fs::u8path("oi_缺陷算子测试_" + std::to_string(nonce));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);

    testInfo(reg);
    testDeviceAndPrecisionForwarding(reg, root);
    testPreprocessNoResizeAndResize(reg, root);
    testOutputsVerdictOrderAndHeatmapImmutability(reg, root);
    testInitAndRunErrors(reg, root);
    testModelReuseAndNeedsStop(reg, root);

    fs::remove_all(root, ec);
    std::cout << (g_failures == 0 ? "all anomaly.dinomaly tests passed" : "FAILED") << " ("
              << g_failures << " failures)\n";
    return g_failures;
}
