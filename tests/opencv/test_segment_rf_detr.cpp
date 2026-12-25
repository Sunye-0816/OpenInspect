// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// segment.rf_detr 插件测试：使用假推理后端（无需真实模型）验证局部双线性掩膜上采样与
// cv::resize 整图放大的一致性、轮廓提取/简化/512 点上限、同查询多类别复用、跨帧掩膜独立、
// 模型错配提示以及各类 init()/run() 错误处理。退出码 = 失败的检查数。
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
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
    oi::Status next_load_status = oi::Status::Ok();
    int infer_calls = 0;
};

FakeConfig g_fake;
std::atomic<int> g_load_calls{0};
std::atomic<int> g_inputs_calls{0};
std::atomic<int> g_outputs_calls{0};

class FakeSegmentBackend : public oi::IInferenceBackend {
public:
    oi::BackendInfo info() const override {
        oi::BackendInfo i;
        i.name = "infer.fake_segment";
        i.version = "0.0.1";
        i.license = "Apache-2.0";
        i.priority = 100;
        return i;
    }

    bool available() const override { return true; }

    oi::Status load(const oi::ModelSpec& spec) override {
        g_load_calls.fetch_add(1, std::memory_order_relaxed);
        if (loaded_) return {oi::StatusCode::kFailedPrecondition, "already loaded"};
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
    return std::make_unique<FakeSegmentBackend>();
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

std::string makeMetaJson(int w, int h, const std::string& classes_json, int max_det = 100,
                         const std::string& task = "segment",
                         const std::string& arch = "rf-detr-seg-nano",
                         const std::string& license = "Apache-2.0") {
    return "{\n"
           "  \"schema_version\": 2,\n"
           "  \"name\": \"test-rfdetr-seg\",\n"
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
           "  \"input_channels\": 3,\n"
           "  \"color\": \"rgb\",\n"
           "  \"resize\": \"stretch\",\n"
           "  \"mean\": [0.0, 0.0, 0.0],\n"
           "  \"std\": [1.0, 1.0, 1.0],\n"
           "  \"classes\": " +
           classes_json +
           ",\n"
           "  \"max_detections\": " +
           std::to_string(max_det) +
           ",\n"
           "  \"onnx_opset\": 17\n"
           "}\n";
}

void setFakeSegShape(int in_h, int in_w, int q, int c, int mh, int mw,
                     bool reverse_outputs = false) {
    g_fake = FakeConfig{};
    g_fake.inputs = {{"input", {1, 3, in_h, in_w}}};
    oi::TensorDesc dets{"dets", {1, q, 4}};
    oi::TensorDesc labels{"labels", {1, q, c}};
    oi::TensorDesc masks{"masks", {1, q, mh, mw}};
    oi::Tensor dets_t{"dets", {1, q, 4}, std::vector<float>(static_cast<std::size_t>(q) * 4, 0.5f)};
    oi::Tensor labels_t{
        "labels",
        {1, q, c},
        std::vector<float>(static_cast<std::size_t>(q) * static_cast<std::size_t>(c), -10.0f)};
    oi::Tensor masks_t{
        "masks",
        {1, q, mh, mw},
        std::vector<float>(static_cast<std::size_t>(q) * static_cast<std::size_t>(mh) *
                               static_cast<std::size_t>(mw),
                           -5.0f)};
    if (reverse_outputs) {
        g_fake.outputs = {masks, labels, dets};
        g_fake.next_outputs = {masks_t, labels_t, dets_t};
    } else {
        g_fake.outputs = {dets, labels, masks};
        g_fake.next_outputs = {dets_t, labels_t, masks_t};
    }
}

std::unique_ptr<oi::IOperator> createAndInit(const oi::Registry& reg, const std::string& op_name,
                                             const oi::Params& params, oi::Status* out_status,
                                             bool set_host = true) {
    auto op = reg.create(op_name);
    if (!op) {
        *out_status = {oi::StatusCode::kNotFound, op_name + " not registered"};
        return nullptr;
    }
    if (set_host) op->setHost({&reg});
    *out_status = op->init(params);
    return op;
}

// 将裁剪掩膜放回整张 W x H 二值图，同时校验裁剪是否紧贴前景像素。
cv::Mat expandAndCheckTightMask(const oi::Detection& det, int img_w, int img_h) {
    cv::Mat full = cv::Mat::zeros(img_h, img_w, CV_8UC1);
    if (det.mask.empty()) {
        CHECK(det.mask_x == 0 && det.mask_y == 0);
        return full;
    }
    CHECK(det.mask.channels == 1 && det.mask.depth == oi::PixelDepth::kU8);
    CHECK(det.mask_x >= 0 && det.mask_y >= 0);
    CHECK(det.mask_x + det.mask.width <= img_w);
    CHECK(det.mask_y + det.mask.height <= img_h);

    bool top_hit = false;
    bool bottom_hit = false;
    bool left_hit = false;
    bool right_hit = false;
    for (int v = 0; v < det.mask.height; ++v) {
        const std::uint8_t* row =
            det.mask.data.get() + static_cast<std::size_t>(v) * det.mask.stride;
        for (int u = 0; u < det.mask.width; ++u) {
            const std::uint8_t px = row[u];
            CHECK(px == 0 || px == 255);
            if (px == 255) {
                full.at<std::uint8_t>(det.mask_y + v, det.mask_x + u) = 255;
                if (v == 0) top_hit = true;
                if (v == det.mask.height - 1) bottom_hit = true;
                if (u == 0) left_hit = true;
                if (u == det.mask.width - 1) right_hit = true;
            }
        }
    }
    // 掩膜四条边都应贴紧目标像素（无多余全黑外边）。
    CHECK(top_hit && bottom_hit && left_hit && right_hit);
    return full;
}

// 参照整张 cv::resize(INTER_LINEAR) > 0 生成参考二值掩膜。
cv::Mat referenceResizeMask(const std::vector<float>& logits, int mh, int mw, int img_w,
                            int img_h) {
    cv::Mat src(mh, mw, CV_32FC1, const_cast<float*>(logits.data()));
    cv::Mat resized;
    cv::resize(src, resized, cv::Size(img_w, img_h), 0.0, 0.0, cv::INTER_LINEAR);
    cv::Mat bin(img_h, img_w, CV_8UC1);
    for (int y = 0; y < img_h; ++y) {
        const float* r = resized.ptr<float>(y);
        std::uint8_t* d = bin.ptr<std::uint8_t>(y);
        for (int x = 0; x < img_w; ++x) {
            d[x] = r[x] > 0.0f ? std::uint8_t{255} : std::uint8_t{0};
        }
    }
    return bin;
}

// 构造 7 种典型形状的 Mh x Mw logits 平面。
enum class MaskShape {
    kCircle,
    kRing,
    kTwoBlobs,
    kEdgeTouch,
    kAllFg,
    kAllEmpty,
    kSingleCell,
};

std::vector<float> makeLogits(MaskShape shape, int mh, int mw) {
    std::vector<float> buf(static_cast<std::size_t>(mh) * static_cast<std::size_t>(mw), -3.0f);
    const double cx = (mw - 1) * 0.5;
    const double cy = (mh - 1) * 0.5;
    const double min_dim = static_cast<double>(std::min(mh, mw));

    for (int y = 0; y < mh; ++y) {
        for (int x = 0; x < mw; ++x) {
            float v = -3.0f;
            switch (shape) {
                case MaskShape::kCircle: {
                    const double d = std::hypot(x - cx, y - cy);
                    v = static_cast<float>(min_dim * 0.28 - d);
                    break;
                }
                case MaskShape::kRing: {
                    const double d = std::hypot(x - (mw * 0.55), y - (mh * 0.45));
                    const double r_out = min_dim * 0.34;
                    const double r_in = min_dim * 0.14;
                    v = static_cast<float>(std::min(r_out - d, d - r_in));
                    break;
                }
                case MaskShape::kTwoBlobs: {
                    const double d1 = std::hypot(x - mw * 0.25, y - mh * 0.28);
                    const double d2 = std::hypot(x - mw * 0.74, y - mh * 0.72);
                    const double r = min_dim * 0.14;
                    v = static_cast<float>(std::max(r - d1, r - d2));
                    break;
                }
                case MaskShape::kEdgeTouch: {
                    // 贴左、上、右、下四个边缘各有一块。
                    const double d_tl = std::hypot(x - 0.5, y - 0.5);
                    const double d_br = std::hypot(x - (mw - 1.5), y - (mh - 1.5));
                    const double r = min_dim * 0.22;
                    v = static_cast<float>(std::max(r - d_tl, r - d_br));
                    break;
                }
                case MaskShape::kAllFg:
                    v = 2.5f;
                    break;
                case MaskShape::kAllEmpty:
                    v = -2.5f;
                    break;
                case MaskShape::kSingleCell:
                    v = (x == mw / 2 && y == mh / 2) ? 4.0f : -2.0f;
                    break;
            }
            buf[static_cast<std::size_t>(y) * static_cast<std::size_t>(mw) +
                static_cast<std::size_t>(x)] = v;
        }
    }
    return buf;
}

double maskIoU(const cv::Mat& a, const cv::Mat& b) {
    CHECK(a.size() == b.size() && a.type() == CV_8UC1 && b.type() == CV_8UC1);
    std::size_t inter = 0;
    std::size_t uni = 0;
    for (int y = 0; y < a.rows; ++y) {
        const std::uint8_t* pa = a.ptr<std::uint8_t>(y);
        const std::uint8_t* pb = b.ptr<std::uint8_t>(y);
        for (int x = 0; x < a.cols; ++x) {
            const bool fa = pa[x] != 0;
            const bool fb = pb[x] != 0;
            if (fa && fb) ++inter;
            if (fa || fb) ++uni;
        }
    }
    return uni == 0 ? 1.0 : static_cast<double>(inter) / static_cast<double>(uni);
}

// ---------- 测试用例 ----------

void testInfo(const oi::Registry& reg) {
    auto op = reg.create("segment.rf_detr");
    CHECK(op != nullptr);
    if (!op) return;
    const oi::OperatorInfo info = op->info();
    CHECK(info.name == "segment.rf_detr");
    CHECK(info.label == "实例分割（RF-DETR-Seg）");
    CHECK(info.version == "0.1.0");
    CHECK(info.license == "Apache-2.0 AND Zlib");
    CHECK(contains(info.summary, "0.5") && contains(info.summary, "mask_x") &&
          contains(info.summary, "512") && contains(info.summary, "R / 4"));
    CHECK(info.inputs.size() == 1 && info.inputs[0].name == "image" &&
          info.inputs[0].type == "Image");
    CHECK(info.outputs.size() == 2 && info.outputs[0].name == "detections" &&
          info.outputs[0].type == "std::vector<Detection>" && info.outputs[1].name == "count" &&
          info.outputs[1].type == "std::int64_t");
    CHECK(info.params.size() == 7);
    bool has_tol = false;
    for (const auto& p : info.params) {
        if (p.name == "contour_tolerance_px") {
            const auto* def = std::get_if<double>(&p.default_value);
            has_tol = (def != nullptr && near(*def, 2.0) && p.advanced && near(p.min, 0.0) &&
                       near(p.max, 50.0) && p.unit == "px");
        }
    }
    CHECK(has_tol);
}

void testMaskInterpolationMatchesResize(const oi::Registry& reg, const fs::path& root) {
    const std::string meta = makeMetaJson(4, 4, R"(["", "part"])", 10);
    const std::string onnx = writeModelDir(root / fs::u8path("掩膜插值对比"), meta);

    struct SizeCase {
        int mh, mw;
        int img_w, img_h;
    };
    const std::vector<SizeCase> size_cases = {
        {28, 28, 713, 509},  // 比掩膜大很多，非整数倍率
        {24, 24, 480, 113},  // 宽高比差异很大（扁宽）
        {24, 24, 117, 460},  // 宽高比差异很大（高瘦）
        {64, 64, 29, 21},    // 比掩膜还小（缩小）
    };
    const std::vector<MaskShape> shapes = {
        MaskShape::kCircle, MaskShape::kRing,     MaskShape::kTwoBlobs,   MaskShape::kEdgeTouch,
        MaskShape::kAllFg,  MaskShape::kAllEmpty, MaskShape::kSingleCell,
    };

    for (const SizeCase& sc : size_cases) {
        setFakeSegShape(4, 4, 1, 2, sc.mh, sc.mw, /*reverse_outputs=*/true);
        oi::Status st;
        auto op = createAndInit(reg, "segment.rf_detr", {{"model_path", onnx}}, &st);
        CHECK(st.ok());
        if (!st.ok()) continue;

        oi::Image img = oi::Image::allocate(sc.img_w, sc.img_h, 3, oi::PixelDepth::kU8);
        for (MaskShape shape : shapes) {
            // reverse_outputs=true: [0]=masks, [1]=labels, [2]=dets
            // 故意把框放在左上角，验证掩膜不会按框裁剪。
            g_fake.next_outputs[2].data = {0.1f, 0.1f, 0.1f, 0.1f};
            g_fake.next_outputs[1].data = {-5.0f, 3.0f};
            const std::vector<float> logits = makeLogits(shape, sc.mh, sc.mw);
            g_fake.next_outputs[0].data = logits;

            oi::Context ctx;
            ctx.set("in.image", img);
            CHECK(op->run(ctx, {"in.image"}, {"seg.detections", "seg.count"}).ok());

            const auto* dets = ctx.get<std::vector<oi::Detection>>("seg.detections");
            const auto* count = ctx.get<std::int64_t>("seg.count");
            CHECK(dets != nullptr && count != nullptr && *count == 1 && dets->size() == 1);
            if (dets == nullptr || dets->size() != 1) continue;

            const oi::Detection& det = (*dets)[0];
            const cv::Mat ref = referenceResizeMask(logits, sc.mh, sc.mw, sc.img_w, sc.img_h);
            const std::size_t ref_fg = static_cast<std::size_t>(cv::countNonZero(ref));

            if (shape == MaskShape::kAllEmpty || ref_fg == 0) {
                CHECK(det.mask.empty());
                CHECK(det.mask_x == 0 && det.mask_y == 0);
                CHECK(det.contours.empty());
                continue;
            }

            const cv::Mat got = expandAndCheckTightMask(det, sc.img_w, sc.img_h);
            cv::Mat diff;
            cv::absdiff(got, ref, diff);
            const std::size_t diff_px = static_cast<std::size_t>(cv::countNonZero(diff));
            const double diff_ratio = static_cast<double>(diff_px) /
                                      static_cast<double>(std::max<std::size_t>(ref_fg, 1));
            CHECK(diff_ratio <= 0.0001);
        }
    }
}

void testContours(const oi::Registry& reg, const fs::path& root) {
    const std::string meta = makeMetaJson(4, 4, R"(["", "ring"])", 10);
    const std::string onnx = writeModelDir(root / fs::u8path("轮廓测试"), meta);

    // 1. 圆环（外轮廓 + 孔）：两条轮廓、坐标加了偏移、奇偶填充回去与掩膜 IoU >= 0.98。
    {
        constexpr int kMh = 48;
        constexpr int kMw = 48;
        constexpr int kImgW = 600;
        constexpr int kImgH = 500;
        setFakeSegShape(4, 4, 1, 2, kMh, kMw);
        oi::Status st;
        auto op = createAndInit(reg, "segment.rf_detr",
                                {{"model_path", onnx}, {"contour_tolerance_px", 1.5}}, &st);
        CHECK(st.ok());
        if (st.ok()) {
            g_fake.next_outputs[0].data = {0.5f, 0.5f, 0.5f, 0.5f};
            g_fake.next_outputs[1].data = {-5.0f, 3.0f};
            g_fake.next_outputs[2].data = makeLogits(MaskShape::kRing, kMh, kMw);

            oi::Image img = oi::Image::allocate(kImgW, kImgH, 3, oi::PixelDepth::kU8);
            oi::Context ctx;
            ctx.set("in.image", img);
            CHECK(op->run(ctx, {"in.image"}, {"seg.detections", "seg.count"}).ok());

            const auto* dets = ctx.get<std::vector<oi::Detection>>("seg.detections");
            CHECK(dets != nullptr && dets->size() == 1);
            if (dets != nullptr && dets->size() == 1) {
                const oi::Detection& det = (*dets)[0];
                CHECK(det.mask_x > 50 && det.mask_y > 30);
                CHECK(det.contours.size() == 2);

                const cv::Mat full_mask = expandAndCheckTightMask(det, kImgW, kImgH);
                // 逐条按奇偶规则（XOR）填回整图，校验与掩膜重合度 >= 0.98。
                cv::Mat filled = cv::Mat::zeros(kImgH, kImgW, CV_8UC1);
                for (const auto& contour : det.contours) {
                    CHECK(contour.size() >= 3 && contour.size() <= 512);
                    std::vector<cv::Point> poly;
                    poly.reserve(contour.size());
                    for (const oi::Point2D& pt : contour) {
                        CHECK(pt.x >= det.mask_x && pt.x < det.mask_x + det.mask.width);
                        CHECK(pt.y >= det.mask_y && pt.y < det.mask_y + det.mask.height);
                        poly.emplace_back(static_cast<int>(std::llround(pt.x)),
                                          static_cast<int>(std::llround(pt.y)));
                    }
                    cv::Mat single = cv::Mat::zeros(kImgH, kImgW, CV_8UC1);
                    const std::vector<std::vector<cv::Point>> one = {poly};
                    cv::fillPoly(single, one, cv::Scalar(255));
                    cv::bitwise_xor(filled, single, filled);
                }
                const double iou = maskIoU(filled, full_mask);
                CHECK(iou >= 0.98);
            }
        }
    }

    // 2. 容差为 0 时不简化（原始点数 <= 512 时保持原点数，显著多于容差 2.0）。
    {
        constexpr int kMh = 32;
        constexpr int kMw = 32;
        constexpr int kImgW = 120;
        constexpr int kImgH = 120;
        setFakeSegShape(4, 4, 1, 2, kMh, kMw);
        oi::Status st0, st2;
        auto op0 = createAndInit(reg, "segment.rf_detr",
                                 {{"model_path", onnx}, {"contour_tolerance_px", 0.0}}, &st0);
        auto op2 = createAndInit(reg, "segment.rf_detr",
                                 {{"model_path", onnx}, {"contour_tolerance_px", 2.0}}, &st2);
        CHECK(st0.ok() && st2.ok());
        if (st0.ok() && st2.ok()) {
            g_fake.next_outputs[0].data = {0.5f, 0.5f, 0.5f, 0.5f};
            g_fake.next_outputs[1].data = {-5.0f, 3.0f};
            g_fake.next_outputs[2].data = makeLogits(MaskShape::kCircle, kMh, kMw);

            oi::Image img = oi::Image::allocate(kImgW, kImgH, 3, oi::PixelDepth::kU8);
            oi::Context ctx0, ctx2;
            ctx0.set("in.image", img);
            ctx2.set("in.image", img);
            CHECK(op0->run(ctx0, {"in.image"}, {"seg.detections", "seg.count"}).ok());
            CHECK(op2->run(ctx2, {"in.image"}, {"seg.detections", "seg.count"}).ok());

            const auto* d0 = ctx0.get<std::vector<oi::Detection>>("seg.detections");
            const auto* d2 = ctx2.get<std::vector<oi::Detection>>("seg.detections");
            CHECK(d0 != nullptr && d2 != nullptr && d0->size() == 1 && d2->size() == 1);
            if (d0 != nullptr && d2 != nullptr && d0->size() == 1 && d2->size() == 1) {
                CHECK((*d0)[0].contours.size() == 1 && (*d2)[0].contours.size() == 1);
                if ((*d0)[0].contours.size() == 1 && (*d2)[0].contours.size() == 1) {
                    const oi::Image& m0 = (*d0)[0].mask;
                    cv::Mat m_copy(m0.height, m0.width, CV_8UC1);
                    for (int r = 0; r < m0.height; ++r) {
                        std::memcpy(m_copy.ptr<std::uint8_t>(r),
                                    m0.data.get() + static_cast<std::size_t>(r) * m0.stride,
                                    static_cast<std::size_t>(m0.width));
                    }
                    std::vector<std::vector<cv::Point>> raw;
                    cv::findContours(m_copy, raw, cv::RETR_CCOMP, cv::CHAIN_APPROX_NONE);
                    CHECK(raw.size() == 1 && raw[0].size() <= 512);
                    CHECK((*d0)[0].contours[0].size() == raw[0].size());
                    CHECK((*d2)[0].contours[0].size() < (*d0)[0].contours[0].size());
                }
            }
        }
    }

    // 3. 超过 512 点的复杂波形轮廓：即使容差设 0，也应加倍容差压到 <= 512 点。
    {
        constexpr int kMh = 108;
        constexpr int kMw = 108;
        constexpr int kImgW = 1400;
        constexpr int kImgH = 1400;
        setFakeSegShape(4, 4, 1, 2, kMh, kMw);
        oi::Status st;
        auto op = createAndInit(reg, "segment.rf_detr",
                                {{"model_path", onnx}, {"contour_tolerance_px", 0.0}}, &st);
        CHECK(st.ok());
        if (st.ok()) {
            // 构造带高频锯齿的大星形，原图轮廓点数远超 2000。
            std::vector<float> star(static_cast<std::size_t>(kMh) * kMw, -3.0f);
            for (int y = 0; y < kMh; ++y) {
                for (int x = 0; x < kMw; ++x) {
                    const double dx = x - (kMw - 1) * 0.5;
                    const double dy = y - (kMh - 1) * 0.5;
                    const double r = std::hypot(dx, dy);
                    const double ang = std::atan2(dy, dx);
                    const double boundary = 36.0 + 10.0 * std::sin(18.0 * ang);
                    star[static_cast<std::size_t>(y) * kMw + static_cast<std::size_t>(x)] =
                        static_cast<float>(boundary - r);
                }
            }
            g_fake.next_outputs[0].data = {0.5f, 0.5f, 0.8f, 0.8f};
            g_fake.next_outputs[1].data = {-5.0f, 3.0f};
            g_fake.next_outputs[2].data = star;

            oi::Image img = oi::Image::allocate(kImgW, kImgH, 3, oi::PixelDepth::kU8);
            oi::Context ctx;
            ctx.set("in.image", img);
            CHECK(op->run(ctx, {"in.image"}, {"seg.detections", "seg.count"}).ok());

            const auto* dets = ctx.get<std::vector<oi::Detection>>("seg.detections");
            CHECK(dets != nullptr && dets->size() == 1);
            if (dets != nullptr && dets->size() == 1) {
                CHECK(!(*dets)[0].contours.empty());
                for (const auto& c : (*dets)[0].contours) {
                    CHECK(c.size() >= 3 && c.size() <= 512);
                }
            }
        }
    }
}

void testSameQueryMultipleClassesAndFrameIsolation(const oi::Registry& reg, const fs::path& root) {
    const std::string meta = makeMetaJson(4, 4, R"(["", "cat", "dog"])", 10);
    const std::string onnx = writeModelDir(root / fs::u8path("多类别与跨帧独立"), meta);

    constexpr int kMh = 24;
    constexpr int kMw = 24;
    setFakeSegShape(4, 4, 2, 3, kMh, kMw);
    oi::Status st;
    auto op = createAndInit(reg, "segment.rf_detr", {{"model_path", onnx}}, &st);
    CHECK(st.ok());
    if (!st.ok()) return;

    // 两个类别（cat=1, dog=2）落在同一个查询 q=0；q=1 另有一个不同的掩膜。
    g_fake.next_outputs[0].data = {
        0.5f, 0.5f, 0.4f, 0.4f,  // q=0
        0.3f, 0.3f, 0.2f, 0.2f,  // q=1
    };
    g_fake.next_outputs[1].data = {
        -5.0f, 3.0f, 2.0f,   // q=0: cat (higher), dog (lower)
        -5.0f, 1.0f, -5.0f,  // q=1: cat
    };
    const std::vector<float> m0 = makeLogits(MaskShape::kCircle, kMh, kMw);
    const std::vector<float> m1 = makeLogits(MaskShape::kEdgeTouch, kMh, kMw);
    g_fake.next_outputs[2].data.clear();
    g_fake.next_outputs[2].data.insert(g_fake.next_outputs[2].data.end(), m0.begin(), m0.end());
    g_fake.next_outputs[2].data.insert(g_fake.next_outputs[2].data.end(), m1.begin(), m1.end());

    oi::Image img = oi::Image::allocate(200, 160, 3, oi::PixelDepth::kU8);
    oi::Context ctx1;
    ctx1.set("in.image", img);
    CHECK(op->run(ctx1, {"in.image"}, {"seg.detections", "seg.count"}).ok());

    const auto* dets1 = ctx1.get<std::vector<oi::Detection>>("seg.detections");
    CHECK(dets1 != nullptr && dets1->size() == 3);
    if (dets1 == nullptr || dets1->size() != 3) return;

    // dets1[0] (q=0, cat) 和 dets1[1] (q=0, dog) 掩膜完全相同且共用底层数据；dets1[2] 不同。
    CHECK((*dets1)[0].class_name == "cat" && (*dets1)[1].class_name == "dog");
    CHECK((*dets1)[0].mask_x == (*dets1)[1].mask_x && (*dets1)[0].mask_y == (*dets1)[1].mask_y);
    CHECK((*dets1)[0].mask.width == (*dets1)[1].mask.width &&
          (*dets1)[0].mask.height == (*dets1)[1].mask.height);
    CHECK((*dets1)[0].mask.data.get() == (*dets1)[1].mask.data.get());
    CHECK((*dets1)[0].contours.size() == (*dets1)[1].contours.size());
    CHECK((*dets1)[2].mask.data.get() != (*dets1)[0].mask.data.get());

    // 保存第 1 次 run() 的掩膜字节副本，随后换掉掩膜再跑第 2 次，核对第 1 次掩膜未被改掉。
    const oi::Image saved_mask = (*dets1)[0].mask;
    const std::size_t saved_bytes = static_cast<std::size_t>(saved_mask.height) * saved_mask.stride;
    std::vector<std::uint8_t> snapshot(saved_mask.data.get(), saved_mask.data.get() + saved_bytes);

    const std::vector<float> m0_new = makeLogits(MaskShape::kAllFg, kMh, kMw);
    g_fake.next_outputs[2].data.clear();
    g_fake.next_outputs[2].data.insert(g_fake.next_outputs[2].data.end(), m0_new.begin(),
                                       m0_new.end());
    g_fake.next_outputs[2].data.insert(g_fake.next_outputs[2].data.end(), m1.begin(), m1.end());

    oi::Context ctx2;
    ctx2.set("in.image", img);
    CHECK(op->run(ctx2, {"in.image"}, {"seg.detections", "seg.count"}).ok());
    const auto* dets2 = ctx2.get<std::vector<oi::Detection>>("seg.detections");
    CHECK(dets2 != nullptr && dets2->size() == 3);
    if (dets2 != nullptr && dets2->size() == 3) {
        CHECK((*dets2)[0].mask.data.get() != saved_mask.data.get());
        CHECK(std::memcmp(saved_mask.data.get(), snapshot.data(), saved_bytes) == 0);
        CHECK((*dets2)[0].mask.width == img.width && (*dets2)[0].mask.height == img.height);
    }
}

void testInitAndRunErrors(const oi::Registry& reg, const fs::path& root) {
    const std::string good_meta = makeMetaJson(4, 4, R"(["", "person", "car"])");
    const std::string good_onnx = writeModelDir(root / fs::u8path("错误_正常分割"), good_meta);

    oi::Status st;

    // 1. 检测模型给 segment.rf_detr：报错提示改用 detect.rf_detr。
    const std::string det_onnx =
        writeModelDir(root / fs::u8path("错误_检测模型"),
                      makeMetaJson(4, 4, R"(["a"])", 10, "detect", "rf-detr-medium"));
    setFakeSegShape(4, 4, 2, 1, 4, 4);
    createAndInit(reg, "segment.rf_detr", {{"model_path", det_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument &&
          contains(st.message(), "detect.rf_detr"));

    // 2. 分割模型给 detect.rf_detr：报错提示改用 segment.rf_detr。
    createAndInit(reg, "detect.rf_detr", {{"model_path", good_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument &&
          contains(st.message(), "segment.rf_detr"));

    // 3. task 是 segment 但 architecture 不是 rf-detr-seg-：
    //    (a) rf-detr-medium -> 提示 detect.rf_detr；(b) 非 rf-detr 前缀 -> kInvalidArgument。
    const std::string bad_arch_det =
        writeModelDir(root / fs::u8path("错误_检测结构名"),
                      makeMetaJson(4, 4, R"(["a"])", 10, "segment", "rf-detr-medium"));
    createAndInit(reg, "segment.rf_detr", {{"model_path", bad_arch_det}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument &&
          contains(st.message(), "detect.rf_detr"));

    const std::string bad_arch_other =
        writeModelDir(root / fs::u8path("错误_其他结构名"),
                      makeMetaJson(4, 4, R"(["a"])", 10, "segment", "yolo-seg"));
    createAndInit(reg, "segment.rf_detr", {{"model_path", bad_arch_other}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    // 4. task 是 detect 但 architecture 是 rf-detr-seg-nano 给 detect.rf_detr -> 提示
    // segment.rf_detr。
    const std::string seg_arch_in_det =
        writeModelDir(root / fs::u8path("错误_分割结构名给检测"),
                      makeMetaJson(4, 4, R"(["a"])", 10, "detect", "rf-detr-seg-nano"));
    createAndInit(reg, "detect.rf_detr", {{"model_path", seg_arch_in_det}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument &&
          contains(st.message(), "segment.rf_detr"));

    // 5. 缺少 masks（只有 2 个输出）。
    setFakeSegShape(4, 4, 2, 3, 4, 4);
    g_fake.outputs.pop_back();
    createAndInit(reg, "segment.rf_detr", {{"model_path", good_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    // 6. 第 3 个输出名不是 masks。
    setFakeSegShape(4, 4, 2, 3, 4, 4);
    g_fake.outputs[2].name = "pred_masks";
    createAndInit(reg, "segment.rf_detr", {{"model_path", good_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    // 7. masks 的 Q 与 dets 不符、维数不对、Mh/Mw 非正、batch 不为 1。
    setFakeSegShape(4, 4, 2, 3, 4, 4);
    g_fake.outputs[2].shape = {1, 5, 4, 4};
    createAndInit(reg, "segment.rf_detr", {{"model_path", good_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    setFakeSegShape(4, 4, 2, 3, 4, 4);
    g_fake.outputs[2].shape = {1, 2, 16};
    createAndInit(reg, "segment.rf_detr", {{"model_path", good_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    setFakeSegShape(4, 4, 2, 3, 4, 4);
    g_fake.outputs[2].shape = {1, 2, 0, 4};
    createAndInit(reg, "segment.rf_detr", {{"model_path", good_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    setFakeSegShape(4, 4, 2, 3, 4, 4);
    g_fake.outputs[2].shape = {2, 2, 4, 4};
    createAndInit(reg, "segment.rf_detr", {{"model_path", good_onnx}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    // 8. contour_tolerance_px 越界或类型不对。
    setFakeSegShape(4, 4, 2, 3, 4, 4);
    createAndInit(reg, "segment.rf_detr",
                  {{"model_path", good_onnx}, {"contour_tolerance_px", -0.1}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    createAndInit(reg, "segment.rf_detr",
                  {{"model_path", good_onnx}, {"contour_tolerance_px", 50.1}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    createAndInit(reg, "segment.rf_detr",
                  {{"model_path", good_onnx}, {"contour_tolerance_px", std::string("2.0")}}, &st);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);

    // 9. run() 里后端返回元素个数不对或输出张量个数不对 -> kInternal。
    setFakeSegShape(4, 4, 2, 3, 4, 4);
    auto op = createAndInit(reg, "segment.rf_detr", {{"model_path", good_onnx}}, &st);
    CHECK(st.ok());
    if (st.ok()) {
        oi::Image img = oi::Image::allocate(16, 16, 3, oi::PixelDepth::kU8);
        oi::Context ctx;
        ctx.set("in.image", img);

        // masks 元素个数不对。
        g_fake.next_outputs[2].data.pop_back();
        CHECK(op->run(ctx, {"in.image"}, {"seg.detections", "seg.count"}).code() ==
              oi::StatusCode::kInternal);

        // 输出张量数量不对（只返回 2 个）。
        g_fake.next_outputs.pop_back();
        CHECK(op->run(ctx, {"in.image"}, {"seg.detections", "seg.count"}).code() ==
              oi::StatusCode::kInternal);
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

std::string makeSegmentFlowJson(const std::string& params_json) {
    return "{\n"
           "  \"format\": \"openinspect.flow\",\n"
           "  \"version\": 1,\n"
           "  \"inputs\": [{\"name\": \"image\", \"type\": \"Image\"}],\n"
           "  \"nodes\": [{\n"
           "    \"id\": \"seg\",\n"
           "    \"op\": \"segment.rf_detr\",\n"
           "    \"params\": {" +
           params_json +
           "},\n"
           "    \"inputs\": {\"image\": \"input.image\"}\n"
           "  }],\n"
           "  \"outputs\": [\"seg.detections\", \"seg.count\"]\n"
           "}\n";
}

void testModelReuseAndNeedsStop(const oi::Registry& reg, const fs::path& root) {
    // 1. 核对 needs_stop 标记。
    auto probe = reg.create("segment.rf_detr");
    CHECK(probe != nullptr);
    if (!probe) return;
    const oi::OperatorInfo info = probe->info();
    const std::set<std::string> expected_needs_stop = {"model_path", "backend", "device",
                                                       "precision"};
    for (const auto& p : info.params) {
        const bool want = expected_needs_stop.count(p.name) > 0;
        CHECK(p.needs_stop == want);
    }

    const std::string meta = makeMetaJson(4, 4, R"(["", "part", "defect"])", 2);
    const fs::path model_dir_a = root / fs::u8path("复用测试_分割A");
    const fs::path model_dir_b = root / fs::u8path("复用测试_分割B");
    const std::string onnx_a = writeModelDir(model_dir_a, meta);
    const std::string onnx_b = writeModelDir(model_dir_b, meta);

    // 3 个查询，16x16 圆形掩膜，方便验证 score_threshold、max_detections、contour_tolerance_px。
    setFakeSegShape(4, 4, 3, 3, 16, 16);
    g_fake.next_outputs[1].data = {
        -10.0f, 2.0f, -10.0f, -10.0f, 0.5f, -10.0f, -10.0f, -10.0f, -0.5f,
    };
    for (int q = 0; q < 3; ++q) {
        float* m = g_fake.next_outputs[2].data.data() + static_cast<std::size_t>(q) * 16 * 16;
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                const double dx = x - 7.5;
                const double dy = y - 7.5;
                m[y * 16 + x] = (dx * dx + dy * dy <= 25.0) ? 3.0f : -3.0f;
            }
        }
    }

    const oi::Image img = oi::Image::allocate(64, 64, 3, oi::PixelDepth::kU8);
    auto runSeg = [&](oi::Flow& f, std::vector<oi::Detection>* out_dets = nullptr) -> std::int64_t {
        oi::Context ctx;
        ctx.set("input.image", img);
        if (!f.run(ctx).ok()) return -1;
        const auto* dets = ctx.get<std::vector<oi::Detection>>("seg.detections");
        const auto* cnt = ctx.get<std::int64_t>("seg.count");
        if (dets == nullptr || cnt == nullptr) return -1;
        if (out_dets != nullptr) *out_dets = *dets;
        return *cnt;
    };

    const std::string base_params =
        "\"model_path\": \"" + jsonEscape(onnx_a) +
        "\", \"score_threshold\": 0.5, \"max_detections\": 1, \"contour_tolerance_px\": 0.0";
    g_load_calls = 0;
    std::unique_ptr<oi::Flow> flow;
    CHECK(oi::Flow::fromJson(makeSegmentFlowJson(base_params), reg, &flow).ok());
    CHECK(g_load_calls.load() == 1);
    std::vector<oi::Detection> base_dets;
    CHECK(flow && runSeg(*flow, &base_dets) == 1);
    CHECK(base_dets.size() == 1 && !base_dets[0].contours.empty());
    const std::size_t raw_pts =
        base_dets.empty() || base_dets[0].contours.empty() ? 0 : base_dets[0].contours[0].size();

    // 删掉 model.json，确认复用时不重新读。
    std::error_code ec;
    fs::remove(model_dir_a / "model.json", ec);

    // 2. 循环注册表里每个非 needs_stop 参数，改值后加载次数必须是 0。
    for (const auto& p : info.params) {
        if (p.needs_stop) continue;
        std::string changed = "\"model_path\": \"" + jsonEscape(onnx_a) + "\"";
        if (p.name == "score_threshold") {
            changed += ", \"score_threshold\": 0.2, \"max_detections\": 1";
        } else if (p.name == "max_detections") {
            changed += ", \"score_threshold\": 0.5, \"max_detections\": 0";
        } else if (p.name == "contour_tolerance_px") {
            changed +=
                ", \"score_threshold\": 0.5, \"max_detections\": 1, \"contour_tolerance_px\": 6.0";
        } else {
            CHECK(false);
        }
        g_load_calls = 0;
        g_inputs_calls = 0;
        g_outputs_calls = 0;
        std::unique_ptr<oi::Flow> next;
        CHECK(oi::Flow::fromJson(makeSegmentFlowJson(changed), reg, &next, "", flow.get()).ok());
        CHECK(g_load_calls.load() == 0);
        CHECK(g_inputs_calls.load() == 0);
        CHECK(g_outputs_calls.load() == 0);
    }

    // 3. 验证 contour_tolerance_px 与 max_detections=0 按新参数生效。
    g_load_calls = 0;
    std::unique_ptr<oi::Flow> simplified;
    CHECK(oi::Flow::fromJson(
              makeSegmentFlowJson("\"model_path\": \"" + jsonEscape(onnx_a) +
                                  "\", \"score_threshold\": 0.2, \"max_detections\": 0, "
                                  "\"contour_tolerance_px\": 6.0"),
              reg, &simplified, "", flow.get())
              .ok());
    CHECK(g_load_calls.load() == 0);
    std::vector<oi::Detection> simp_dets;
    CHECK(simplified && runSeg(*simplified, &simp_dets) == 2);
    CHECK(simp_dets.size() == 2 && !simp_dets[0].contours.empty());
    if (!simp_dets.empty() && !simp_dets[0].contours.empty()) {
        CHECK(simp_dets[0].contours[0].size() < raw_pts);
    }

    // 恢复 model.json 供重新加载测试。
    std::ofstream(model_dir_a / "model.json", std::ios::binary) << meta;

    // 4. 改每一个带 needs_stop 的参数都重新加载。
    for (const auto& p : info.params) {
        if (!p.needs_stop) continue;
        std::string changed = "\"model_path\": \"" +
                              jsonEscape(p.name == "model_path" ? onnx_b : onnx_a) +
                              "\", \"score_threshold\": 0.5, \"max_detections\": 1";
        if (p.name == "backend") changed += ", \"backend\": \"infer.fake_segment\"";
        if (p.name == "device") changed += ", \"device\": \"cpu\"";
        if (p.name == "precision") changed += ", \"precision\": \"fp16\"";
        g_load_calls = 0;
        std::unique_ptr<oi::Flow> reloaded;
        CHECK(
            oi::Flow::fromJson(makeSegmentFlowJson(changed), reg, &reloaded, "", flow.get()).ok());
        CHECK(g_load_calls.load() == 1);
    }

    // 5. 生命周期独立。
    {
        std::unique_ptr<oi::Flow> f_old;
        CHECK(oi::Flow::fromJson(makeSegmentFlowJson(base_params), reg, &f_old).ok());
        g_load_calls = 0;
        std::unique_ptr<oi::Flow> f_new;
        CHECK(oi::Flow::fromJson(
                  makeSegmentFlowJson("\"model_path\": \"" + jsonEscape(onnx_a) +
                                      "\", \"score_threshold\": 0.2, \"max_detections\": 3"),
                  reg, &f_new, "", f_old.get())
                  .ok());
        CHECK(g_load_calls.load() == 0);
        f_old.reset();
        CHECK(runSeg(*f_new) == 3);
    }
    {
        std::unique_ptr<oi::Flow> f_old;
        CHECK(oi::Flow::fromJson(makeSegmentFlowJson(base_params), reg, &f_old).ok());
        g_load_calls = 0;
        std::unique_ptr<oi::Flow> f_new;
        CHECK(oi::Flow::fromJson(makeSegmentFlowJson("\"model_path\": \"" + jsonEscape(onnx_a) +
                                                     "\", \"score_threshold\": 0.9"),
                                 reg, &f_new, "", f_old.get())
                  .ok());
        CHECK(g_load_calls.load() == 0);
        f_new.reset();
        CHECK(runSeg(*f_old) == 1);
    }

    // 6. 旧实例 init() 失败时不共用。
    {
        auto failed_op = reg.create("segment.rf_detr");
        failed_op->setHost({&reg, nullptr});
        CHECK(!failed_op->init({{"model_path", onnx_a}, {"contour_tolerance_px", -1.0}}).ok());

        g_load_calls = 0;
        auto fresh_op = reg.create("segment.rf_detr");
        fresh_op->setHost({&reg, failed_op.get()});
        CHECK(fresh_op->init({{"model_path", onnx_a}}).ok());
        CHECK(g_load_calls.load() == 1);
    }

    // 7. 并发安全（TSan）：旧实例在一线程一直 run()，另一线程连着建 200 个新实例再放掉。
    {
        std::unique_ptr<oi::Flow> running_flow;
        CHECK(oi::Flow::fromJson(makeSegmentFlowJson(base_params), reg, &running_flow).ok());
        g_load_calls = 0;
        g_inputs_calls = 0;
        g_outputs_calls = 0;

        std::atomic<bool> stop_worker{false};
        std::atomic<bool> worker_ok{true};
        std::atomic<int> runs{0};
        std::thread worker([&] {
            while (!stop_worker.load(std::memory_order_acquire) ||
                   runs.load(std::memory_order_relaxed) < 10) {
                std::vector<oi::Detection> d;
                if (runSeg(*running_flow, &d) != 1 || d.size() != 1 || d[0].contours.empty() ||
                    d[0].contours[0].size() != raw_pts) {
                    worker_ok.store(false, std::memory_order_relaxed);
                }
                runs.fetch_add(1, std::memory_order_relaxed);
            }
        });

        for (int i = 0; i < 200; ++i) {
            const double thr = 0.1 + static_cast<double>(i % 8) * 0.1;
            const double tol = static_cast<double>(i % 6);
            const std::string p = "\"model_path\": \"" + jsonEscape(onnx_a) +
                                  "\", \"score_threshold\": " + std::to_string(thr) +
                                  ", \"contour_tolerance_px\": " + std::to_string(tol);
            std::unique_ptr<oi::Flow> tmp;
            CHECK(
                oi::Flow::fromJson(makeSegmentFlowJson(p), reg, &tmp, "", running_flow.get()).ok());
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
        fs::temp_directory_path() / fs::u8path("oi_分割算子测试_" + std::to_string(nonce));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);

    testInfo(reg);
    testMaskInterpolationMatchesResize(reg, root);
    testContours(reg, root);
    testSameQueryMultipleClassesAndFrameIsolation(reg, root);
    testInitAndRunErrors(reg, root);
    testModelReuseAndNeedsStop(reg, root);

    fs::remove_all(root, ec);
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
