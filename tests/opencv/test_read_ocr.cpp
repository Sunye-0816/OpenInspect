// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// read.ocr、read.ocr_fixtured 的测试（任务 037）。用假的推理后端，不要真模型：
//   - 找字的假模型：不是黑色的像素就是文字；
//   - 读字的假模型：一种颜色代表一个字。色块画在白底的上半截，倒过来时在下半截，得分就低。
// 这样从图到结果的坐标换算、裁剪、方向、解码都是真的在跑。退出码 = 失败的检查数。
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <opencv2/imgproc.hpp>
#include <random>
#include <string>
#include <system_error>
#include <vector>

#include "oi/cv_bridge.h"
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

bool near(double a, double b, double tol) { return std::isfinite(a) && std::fabs(a - b) <= tol; }

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

// ---------- 假模型 ----------

// 字和颜色（B、G、R）。O 是紫色，读字的假模型觉得它六成像 O、三成像 0。
const std::vector<std::string> kClasses = {"", "A", "B", "C", "0", "O", "7", " "};
const std::map<char, cv::Scalar> kColors = {
    {'A', {0, 0, 255}},   {'B', {0, 255, 0}},   {'C', {255, 0, 0}},    {'0', {0, 255, 255}},
    {'O', {255, 0, 255}}, {'7', {255, 255, 0}}, {' ', {128, 128, 128}}};

struct Fake {
    bool fixed = false;  // 只支持 static_shapes 给的尺寸，像 TensorRT
    bool wrong_output = false;
    oi::Status load_status = oi::Status::Ok();
    std::vector<oi::ModelSpec> loads;
    std::vector<std::vector<std::int64_t>> det_shapes;
    std::vector<std::vector<std::int64_t>> rec_shapes;
};
Fake g_fake;

class FakeOcrBackend : public oi::IInferenceBackend {
public:
    oi::BackendInfo info() const override {
        oi::BackendInfo i;
        i.name = "infer.fake_ocr";
        i.version = "0.0.1";
        i.license = "Apache-2.0";
        i.priority = 100;
        return i;
    }
    bool available() const override { return true; }
    oi::Status load(const oi::ModelSpec& spec) override {
        g_fake.loads.push_back(spec);
        if (!g_fake.load_status.ok()) return g_fake.load_status;
        detects_ = contains(spec.onnx_path, "det");
        shape_ = detects_ ? std::vector<std::int64_t>{-1, 3, -1, -1}
                          : std::vector<std::int64_t>{-1, 3, 48, -1};
        if (g_fake.fixed) shape_ = spec.static_shapes.at(0);
        return oi::Status::Ok();
    }
    std::vector<oi::TensorDesc> inputs() const override { return {{"x", shape_}}; }
    std::vector<oi::TensorDesc> outputs() const override {
        if (detects_) return {{"out", {-1, 1, -1, -1}}};
        return {{"out", {-1, -1, static_cast<std::int64_t>(kClasses.size())}}};
    }
    oi::Status infer(const std::vector<oi::Tensor>& in, std::vector<oi::Tensor>* out) override {
        const oi::Tensor& x = in.at(0);
        (detects_ ? g_fake.det_shapes : g_fake.rec_shapes).push_back(x.shape);
        for (std::size_t i = 0; i < shape_.size(); ++i) {
            if (shape_[i] != -1 && shape_[i] != x.shape.at(i)) {
                return {oi::StatusCode::kInvalidArgument, "unexpected input shape"};
            }
        }
        const int h = static_cast<int>(x.shape[2]);
        const int w = static_cast<int>(x.shape[3]);
        out->resize(1);
        if (g_fake.wrong_output) {
            (*out)[0].data.assign(5, 0.0f);
        } else if (detects_) {
            detect(x, h, w, &(*out)[0]);
        } else {
            recognize(x, h, w, &(*out)[0]);
        }
        return oi::Status::Ok();
    }

private:
    static float at(const oi::Tensor& x, int h, int w, int c, int row, int col) {
        return x.data[static_cast<std::size_t>((c * h + row) * w + col)];
    }

    // 不是黑色的像素是文字。补进去的 0
    // 在归一化以前不是黑色，所以固定尺寸时能发现有没有去掉补的部分。
    static void detect(const oi::Tensor& x, int h, int w, oi::Tensor* out) {
        const double mean[3] = {0.485, 0.456, 0.406};
        const double stddev[3] = {0.229, 0.224, 0.225};
        out->shape = {1, 1, h, w};
        out->data.assign(static_cast<std::size_t>(h) * static_cast<std::size_t>(w), 0.0f);
        for (int row = 0; row < h; ++row) {
            for (int col = 0; col < w; ++col) {
                double top = 0.0;
                for (int c = 0; c < 3; ++c) {
                    top = std::max(top, at(x, h, w, c, row, col) * stddev[c] + mean[c]);
                }
                out->data[static_cast<std::size_t>(row * w + col)] = top > 0.4 ? 0.9f : 0.02f;
            }
        }
    }

    // 每 8 列一个时间步，看这一列里色块的颜色。
    static void recognize(const oi::Tensor& x, int h, int w, oi::Tensor* out) {
        const int steps = w / 8;
        const std::size_t slots = kClasses.size();
        out->shape = {1, steps, static_cast<std::int64_t>(slots)};
        out->data.assign(static_cast<std::size_t>(steps) * slots, 0.0f);
        for (int t = 0; t < steps; ++t) {
            std::map<std::size_t, int> votes;
            double rows = 0.0, colored = 0.0;
            int row_count = 0;
            for (int row = 0; row < h; ++row) {
                int bits = 0;
                bool gray = true;
                bool unsure = false;
                for (int c = 0; c < 3; ++c) {
                    const float v = at(x, h, w, c, row, t * 8 + 4);
                    gray = gray && std::fabs(v) < 0.1f && v != 0.0f;
                    unsure = unsure || std::fabs(v) < 0.7f;
                    if (v > 0.0f) bits |= 1 << c;
                }
                if (!gray && (unsure || bits == 0)) continue;
                rows += row;
                ++row_count;
                if (!gray && bits == 7) continue;
                // 顺序同 kClasses：红、绿、蓝、黄、紫、青，灰色是空格。
                const std::map<int, std::size_t> by_color = {{4, 1}, {2, 2}, {1, 3},
                                                             {6, 4}, {5, 5}, {3, 6}};
                ++votes[gray ? 7 : by_color.at(bits)];
                colored += row;
            }
            float* p = out->data.data() + static_cast<std::size_t>(t) * slots;
            std::size_t best = 0;
            int best_votes = 2;
            int total = 0;
            for (const auto& [slot, n] : votes) {
                total += n;
                if (n > best_votes) {
                    best_votes = n;
                    best = slot;
                }
            }
            if (best == 0) {
                p[0] = 0.99f;
                continue;
            }
            const bool upright = colored / total < rows / row_count;
            if (best == 5) {
                p[5] = 0.6f;
                p[4] = 0.3f;
            } else {
                p[best] = upright ? 0.95f : 0.5f;
            }
        }
    }

    bool detects_ = false;
    std::vector<std::int64_t> shape_;
};

std::unique_ptr<oi::IInferenceBackend> makeFakeBackend() {
    return std::make_unique<FakeOcrBackend>();
}

// ---------- 画图 ----------

constexpr int kLineHeight = 40;

// 在 canvas 上画一行字，中心在 center，方向 angle_deg（图上看逆时针为正）。每个字占 80 宽，色块 40
// 宽。
void drawLine(cv::Mat* canvas, const std::string& text, cv::Point2d center, double angle_deg = 0) {
    cv::Mat patch(kLineHeight, static_cast<int>(text.size()) * 80, CV_8UC3, cv::Scalar::all(255));
    for (std::size_t i = 0; i < text.size(); ++i) {
        const cv::Rect block(static_cast<int>(i) * 80 + 20, 4, 40, 18);
        patch(block).setTo(kColors.at(text[i]));
    }
    const cv::Point2f middle((patch.cols - 1) / 2.0f, (patch.rows - 1) / 2.0f);
    cv::Mat map = cv::getRotationMatrix2D(middle, angle_deg, 1.0);
    map.at<double>(0, 2) += center.x - middle.x;
    map.at<double>(1, 2) += center.y - middle.y;
    cv::Mat mask(patch.size(), CV_8U, cv::Scalar(255));
    cv::Mat placed, placed_mask;
    cv::warpAffine(patch, placed, map, canvas->size(), cv::INTER_NEAREST);
    cv::warpAffine(mask, placed_mask, map, canvas->size(), cv::INTER_NEAREST);
    placed.copyTo(*canvas, placed_mask);
}

cv::Mat black(int width, int height) { return cv::Mat(height, width, CV_8UC3, cv::Scalar::all(0)); }

// ---------- 跑算子 ----------

fs::path g_dir;

std::string modelPath(const std::string& kind) {
    return (g_dir / fs::u8path(u8"文字模型") / kind / "model.onnx").u8string();
}

void writeModel(const std::string& kind, const std::string& task, const std::string& resize,
                const std::string& classes, const std::string& license = "Apache-2.0") {
    const fs::path file = fs::u8path(modelPath(kind));
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << "";
    const bool rec = task == "text_recognize";
    std::ofstream(file.parent_path() / "model.json", std::ios::binary)
        << "{\"schema_version\": 2, \"name\": \"" << kind << "\", \"task\": \"" << task
        << "\", \"architecture\": \"fake\", \"license\": \"" << license
        << "\", \"input_width\": " << (rec ? 3200 : 4000)
        << ", \"input_height\": " << (rec ? 48 : 4000) << ", \"color\": \"bgr\", \"resize\": \""
        << resize << "\", \"onnx_opset\": 11, "
        << (rec ? "\"mean\": [0.5, 0.5, 0.5], \"std\": [0.5, 0.5, 0.5], " : "")
        << "\"classes\": " << classes << "}";
}

oi::Params customParams(oi::Params extra = {}) {
    oi::Params p = std::move(extra);
    p.emplace("model", std::string("custom"));
    p.emplace("det_model_path", modelPath("det"));
    p.emplace("rec_model_path", modelPath("rec"));
    return p;
}

struct Outcome {
    oi::Status status = oi::Status::Ok();
    std::vector<oi::Detection> detections;
    std::int64_t count = -1;
    std::string text;
};

oi::Status initOnly(const oi::Registry& reg, const oi::Params& params,
                    const std::string& op_name = "read.ocr") {
    auto op = reg.create(op_name);
    if (!op) return {oi::StatusCode::kNotFound, op_name + " is not registered"};
    op->setHost({&reg});
    return op->init(params);
}

Outcome readImage(const oi::Registry& reg, const cv::Mat& mat, const oi::Params& extra = {},
                  const std::vector<oi::Pose2D>* poses = nullptr) {
    Outcome r;
    auto op = reg.create(poses ? "read.ocr_fixtured" : "read.ocr");
    if (!op) {
        r.status = {oi::StatusCode::kNotFound, "not registered"};
        return r;
    }
    op->setHost({&reg});
    r.status = op->init(customParams(extra));
    if (!r.status.ok()) return r;
    oi::Image image;
    r.status = oi::fromMat(mat, &image);
    if (!r.status.ok()) return r;
    oi::Context ctx;
    ctx.set("in.image", image);
    std::vector<std::string> inputs = {"in.image"};
    if (poses) {
        ctx.set("in.poses", *poses);
        inputs.push_back("in.poses");
    }
    r.status = op->run(ctx, inputs, {"r.detections", "r.count", "r.text"});
    if (!r.status.ok()) return r;
    if (const auto* d = ctx.get<std::vector<oi::Detection>>("r.detections")) r.detections = *d;
    if (const auto* n = ctx.get<std::int64_t>("r.count")) r.count = *n;
    if (const auto* s = ctx.get<std::string>("r.text")) r.text = *s;
    return r;
}

void expectText(const Outcome& r, const std::string& text, int line) {
    if (r.status.ok() && r.text == text) return;
    ++g_failures;
    std::cerr << __FILE__ << ":" << line << ": expected '" << text << "', got '" << r.text << "' "
              << r.status.message() << "\n";
}
#define EXPECT_TEXT(r, text) expectText(r, text, __LINE__)

// 找字的后处理往外扩的距离：面积 × 1.4 ÷ 周长。
double grown(double w, double h) { return 2.0 * w * h * 1.4 / (2.0 * (w + h)); }

// ---------- 用例 ----------

void testInfo(const oi::Registry& reg) {
    for (const std::string name : {"read.ocr", "read.ocr_fixtured"}) {
        auto op = reg.create(name);
        CHECK(op != nullptr);
        if (!op) continue;
        const oi::OperatorInfo info = op->info();
        CHECK(info.name == name);
        CHECK(info.license == "Apache-2.0 AND Zlib");
        CHECK(info.inputs.size() == (name == "read.ocr" ? 1u : 2u));
        CHECK(info.outputs.size() == 3);
        CHECK(info.outputs[0].type == "std::vector<Detection>" &&
              info.outputs[0].name == "detections");
        CHECK(info.outputs[1].type == "std::int64_t" && info.outputs[1].name == "count");
        CHECK(info.outputs[2].type == "std::string" && info.outputs[2].name == "text");
        CHECK(!info.side_effects);
    }
}

void testLinesInOrder(const oi::Registry& reg) {
    cv::Mat img = black(1000, 500);
    drawLine(&img, "B7", {250, 402});  // 和 C0 同一行，差两个像素
    drawLine(&img, "C0", {700, 400});
    drawLine(&img, "A A", {300, 100});
    const Outcome r = readImage(reg, img);
    EXPECT_TEXT(r, "A A\nB7\nC0");
    CHECK(r.count == 3 && r.detections.size() == 3);
    if (r.detections.size() != 3) return;
    const oi::Detection& d = r.detections[0];
    CHECK(d.text == "A A" && d.class_name == "text" && d.class_id == 0);
    CHECK(near(d.confidence, 0.95, 1e-4));  // 空格的得分不算
    CHECK(d.box.kind == oi::Region::Kind::kRotatedRect);
    CHECK(near(d.box.cx, 300, 1.0) && near(d.box.cy, 100, 1.0));
    CHECK(near(d.box.width, 240 + grown(240, 40), 3.0));
    CHECK(near(d.box.height, 40 + grown(240, 40), 3.0));
    CHECK(near(d.box.angle_deg, 0.0, 0.1));
    CHECK(d.contours.size() == 1 && d.contours[0].size() == 4);
    if (d.contours.size() == 1 && d.contours[0].size() == 4) {
        const auto& c = d.contours[0];
        CHECK(near(c[0].x, d.box.cx - d.box.width / 2, 0.5));
        CHECK(near(c[0].y, d.box.cy - d.box.height / 2, 0.5));
        CHECK(near(c[2].x, d.box.cx + d.box.width / 2, 0.5));
        CHECK(near(c[2].y, d.box.cy + d.box.height / 2, 0.5));
        CHECK(c[1].x > c[0].x && c[3].y > c[0].y);
    }
}

void testDirections(const oi::Registry& reg) {
    for (const double angle : {0.0, 25.0, -30.0, 90.0, -90.0, 120.0, 180.0, 200.0 - 360.0}) {
        cv::Mat img = black(600, 600);
        drawLine(&img, "AB7", {310, 290}, angle);
        const Outcome r = readImage(reg, img);
        EXPECT_TEXT(r, "AB7");
        if (r.detections.size() != 1) continue;
        const oi::Detection& d = r.detections[0];
        const double diff = std::remainder(d.box.angle_deg - angle, 360.0);
        if (!near(diff, 0.0, 1.0)) std::cerr << angle << " read as " << d.box.angle_deg << "\n";
        CHECK(near(diff, 0.0, 1.0));
        CHECK(near(d.box.cx, 310, 1.5) && near(d.box.cy, 290, 1.5));
        CHECK(near(d.confidence, 0.95, 1e-4));
        // 第一个角是字自己的左上角。
        const double rad = angle * CV_PI / 180.0;
        const double w = d.box.width / 2, h = d.box.height / 2;
        CHECK(near(d.contours[0][0].x, d.box.cx - w * std::cos(rad) - h * std::sin(rad), 3.0));
        CHECK(near(d.contours[0][0].y, d.box.cy + w * std::sin(rad) - h * std::cos(rad), 3.0));
    }

    // 关掉以后倒着的字照读，内容是反的，得分低。
    cv::Mat img = black(600, 200);
    drawLine(&img, "AB7", {300, 100}, 180.0);
    Outcome r = readImage(reg, img, {{"read_flipped", false}});
    EXPECT_TEXT(r, "7BA");
    if (r.detections.size() == 1) CHECK(near(r.detections[0].confidence, 0.5, 1e-4));
    r = readImage(reg, img, {{"read_flipped", false}, {"min_score", 0.6}});
    EXPECT_TEXT(r, "");
    CHECK(r.count == 0);

    // 整个标签倒着放：按字自己的方向，先读第一行。
    img = black(600, 300);
    drawLine(&img, "AB", {300, 80});
    drawLine(&img, "C7", {300, 220});
    cv::rotate(img, img, cv::ROTATE_180);
    EXPECT_TEXT(readImage(reg, img), "AB\nC7");
    cv::rotate(img, img, cv::ROTATE_90_CLOCKWISE);
    EXPECT_TEXT(readImage(reg, img), "AB\nC7");
}

void testRegion(const oi::Registry& reg) {
    cv::Mat img = black(1200, 800);
    drawLine(&img, "AB", {300, 200}, 20.0);
    drawLine(&img, "C7", {900, 600});
    // 只看斜着的那一行，坐标还是整张图的。
    const oi::Params region = {{"center_x", 305.0},
                               {"center_y", 195.0},
                               {"width", 400.0},
                               {"height", 160.0},
                               {"angle_deg", 15.0}};
    Outcome r = readImage(reg, img, region);
    EXPECT_TEXT(r, "AB");
    if (r.detections.size() == 1) {
        CHECK(near(r.detections[0].box.cx, 300, 1.5) && near(r.detections[0].box.cy, 200, 1.5));
        CHECK(near(r.detections[0].box.angle_deg, 20.0, 1.0));
    }
    // 区域决定从左到右的方向：区域倒过来，里面正着的字算倒着的，照样读对。
    oi::Params upside = region;
    upside["angle_deg"] = 195.0;
    r = readImage(reg, img, upside);
    EXPECT_TEXT(r, "AB");
    if (r.detections.size() == 1) CHECK(near(r.detections[0].box.angle_deg, 20.0, 1.0));

    // 有一半在图外，和全在图外。
    r = readImage(reg, img,
                  {{"center_x", 1100.0}, {"center_y", 700.0}, {"width", 700.0}, {"height", 400.0}});
    EXPECT_TEXT(r, "C7");
    r = readImage(
        reg, img,
        {{"center_x", 5000.0}, {"center_y", -9000.0}, {"width", 700.0}, {"height", 400.0}});
    EXPECT_TEXT(r, "");
    CHECK(r.status.ok() && r.count == 0);
    // 宽或高是 0 时看整张图。
    EXPECT_TEXT(readImage(reg, img, {{"width", 100.0}}), "AB\nC7");

    // 区域正好框住字：找字以前四周补 32 像素，304×104 取到 32 的倍数。
    g_fake = Fake{};
    r = readImage(reg, img,
                  {{"center_x", 900.0}, {"center_y", 600.0}, {"width", 240.0}, {"height", 40.0}});
    EXPECT_TEXT(r, "C7");
    CHECK(g_fake.det_shapes == (std::vector<std::vector<std::int64_t>>{{1, 3, 96, 320}}));
    if (r.detections.size() == 1) {
        CHECK(near(r.detections[0].box.cx, 900, 1.5) && near(r.detections[0].box.cy, 600, 1.5));
    }
}

void testFixtured(const oi::Registry& reg) {
    cv::Mat img = black(1000, 800);
    drawLine(&img, "B0", {600, 500}, 30.0);
    drawLine(&img, "AA", {200, 100});
    // 位姿转了 30°、放大 2 倍：顺着字的方向看，字在参考点右边 200、下边 100 处。
    const double rad = 30.0 * CV_PI / 180.0;
    oi::Pose2D pose;
    pose.x_px = 600 - 200 * std::cos(rad) - 100 * std::sin(rad);
    pose.y_px = 500 + 200 * std::sin(rad) - 100 * std::cos(rad);
    pose.angle_deg = 30.0;
    const oi::Params params = {{"center_x", 100.0},
                               {"center_y", 50.0},
                               {"width", 130.0},
                               {"height", 60.0},
                               {"pose_index", std::int64_t{1}}};
    pose.scale = 2.0;  // 偏移和大小都跟着放大
    std::vector<oi::Pose2D> poses = {oi::Pose2D{}, pose};
    Outcome r = readImage(reg, img, params, &poses);
    EXPECT_TEXT(r, "B0");
    if (r.detections.size() == 1) {
        // 区域偏了或者小了，字会被切掉一截，位置和宽就不对。
        const oi::Region& box = r.detections[0].box;
        CHECK(near(box.angle_deg, 30.0, 1.0));
        CHECK(near(box.cx, 600, 2.0) && near(box.cy, 500, 2.0));
        CHECK(near(box.width, 160 + grown(160, 40), 4.0));
    }

    poses.pop_back();  // 没定位到：什么都没读到，不算出错
    r = readImage(reg, img, params, &poses);
    CHECK(r.status.ok() && r.count == 0 && r.text.empty() && r.detections.empty());
}

void testSingleLine(const oi::Registry& reg) {
    cv::Mat img = black(800, 300);
    drawLine(&img, "A0C", {400, 150}, 10.0);
    g_fake = Fake{};
    const Outcome r = readImage(reg, img,
                                {{"layout", std::string("line")},
                                 {"center_x", 400.0},
                                 {"center_y", 150.0},
                                 {"width", 240.0},
                                 {"height", 40.0},
                                 {"angle_deg", 10.0}});
    EXPECT_TEXT(r, "A0C");
    CHECK(g_fake.det_shapes.empty() && g_fake.loads.size() == 1);
    if (r.detections.size() == 1) {
        CHECK(near(r.detections[0].box.width, 240, 1e-6));
        CHECK(near(r.detections[0].box.height, 40, 1e-6));
        CHECK(near(r.detections[0].box.angle_deg, 10.0, 1e-6));
        CHECK(near(r.detections[0].box.cx, 400, 1e-6) && near(r.detections[0].box.cy, 150, 1e-6));
    }
}

void testCharset(const oi::Registry& reg) {
    cv::Mat img = black(800, 200);
    drawLine(&img, "7O 0", {400, 100});
    Outcome r = readImage(reg, img);
    EXPECT_TEXT(r, "7O 0");
    if (r.detections.size() == 1) CHECK(near(r.detections[0].confidence, 0.6, 1e-4));

    // 只有数字：六成像 O、三成像 0 的就是 0，得分在数字里重新分；没列空格，空格去掉。
    r = readImage(reg, img, {{"charset", std::string("0-9")}});
    EXPECT_TEXT(r, "700");
    if (r.detections.size() == 1) CHECK(near(r.detections[0].confidence, 1.0, 1e-4));
    EXPECT_TEXT(readImage(reg, img, {{"charset", std::string("07 ")}}), "70 0");

    // 图上的字根本不在限定里：不悄悄丢掉，给最像的，得分是 0，默认就不要了。
    r = readImage(reg, img, {{"charset", std::string("A-C")}, {"min_score", 0.0}});
    CHECK(r.count == 1 && r.text.size() == 3);
    if (r.detections.size() == 1) CHECK(r.detections[0].confidence < 0.01f);
    CHECK(readImage(reg, img, {{"charset", std::string("A-C")}}).count == 0);

    const auto invalid = [&](const std::string& charset, const std::string& expect) {
        const oi::Status st = initOnly(reg, customParams({{"charset", charset}}));
        CHECK(st.code() == oi::StatusCode::kInvalidArgument);
        if (!contains(st.message(), expect)) std::cerr << charset << ": " << st.message() << "\n";
        CHECK(contains(st.message(), expect));
    };
    invalid("A中", "cannot read \"中\"");
    invalid("C-A", "backwards");
    invalid(" ", "other than the space");
    invalid("A\xFF", "UTF-8");
    invalid("-", "cannot read \"-\"");
}

void testDotPitch(const oi::Registry& reg) {
    // 中间断开 3 像素的一行字。模糊以后连成一行，色块中间的颜色还在。
    cv::Mat img = black(1000, 300);
    drawLine(&img, "AB", {300, 150});
    drawLine(&img, "C7", {463, 150});
    const cv::Mat before = img.clone();
    EXPECT_TEXT(readImage(reg, img), "AB\nC7");
    EXPECT_TEXT(readImage(reg, img, {{"dot_pitch", 16.0}}), "ABC7");
    CHECK(cv::norm(img, before, cv::NORM_INF) == 0.0);  // 不改输入的图

    // 只看一个区域时一样。
    const oi::Params region = {{"dot_pitch", 16.0},
                               {"center_x", 383.0},
                               {"center_y", 150.0},
                               {"width", 500.0},
                               {"height", 100.0}};
    EXPECT_TEXT(readImage(reg, img, region), "ABC7");
}

void testFixedShapes(const oi::Registry& reg) {
    cv::Mat img = black(1000, 420);
    drawLine(&img, "A0B7", {400, 100});
    drawLine(&img, "C7", {700, 300}, 180.0);
    g_fake = Fake{};
    const Outcome dynamic = readImage(reg, img, {{"max_side", std::int64_t{640}}});
    EXPECT_TEXT(dynamic, "A0B7\nC7");
    CHECK(g_fake.loads.size() == 2);
    // 缩小到 640 × 269，各取最近的 32 的倍数。
    CHECK(g_fake.det_shapes == (std::vector<std::vector<std::int64_t>>{{1, 3, 256, 640}}));

    g_fake = Fake{};
    g_fake.fixed = true;
    const Outcome fixed = readImage(reg, img, {{"max_side", std::int64_t{640}}});
    EXPECT_TEXT(fixed, "A0B7\nC7");
    CHECK(g_fake.det_shapes == (std::vector<std::vector<std::int64_t>>{{1, 3, 640, 640}}));
    CHECK(g_fake.loads.size() == 4);  // 找字一个，读字三种宽度
    for (const oi::ModelSpec& spec : g_fake.loads) CHECK(spec.static_shapes.size() == 1);
    CHECK(fixed.detections.size() == dynamic.detections.size());
    for (std::size_t i = 0; i < std::min(fixed.detections.size(), dynamic.detections.size()); ++i) {
        CHECK(near(fixed.detections[i].box.cx, dynamic.detections[i].box.cx, 1e-6));
        CHECK(near(fixed.detections[i].box.width, dynamic.detections[i].box.width, 1e-6));
    }

    // 按行的长短用不同的宽度：10 个字是 800 × 40，也就是 960 × 48，用 1280 的。
    g_fake = Fake{};
    g_fake.fixed = true;
    img = black(800, 40);
    drawLine(&img, "ABC07ABC07", {399.5, 19.5});
    EXPECT_TEXT(readImage(reg, img, {{"layout", std::string("line")}}), "ABC07ABC07");
    CHECK(g_fake.rec_shapes == (std::vector<std::vector<std::int64_t>>{{1, 3, 48, 1280}}));
    g_fake = Fake{};
    EXPECT_TEXT(readImage(reg, img, {{"layout", std::string("line")}}), "ABC07ABC07");
    CHECK(g_fake.rec_shapes == (std::vector<std::vector<std::int64_t>>{{1, 3, 48, 960}}));
}

void testPixelTypes(const oi::Registry& reg) {
    cv::Mat img = black(600, 200);
    drawLine(&img, "A07", {300, 100});
    cv::Mat other;
    img.convertTo(other, CV_16U, 257.0);
    EXPECT_TEXT(readImage(reg, other), "A07");
    img.convertTo(other, CV_32F, 1.0 / 255.0);
    EXPECT_TEXT(readImage(reg, other), "A07");
    cv::cvtColor(img, other, cv::COLOR_BGR2BGRA);
    EXPECT_TEXT(readImage(reg, other), "A07");
    // 灰度图能跑，这里没有颜色，读不出字。
    cv::cvtColor(img, other, cv::COLOR_BGR2GRAY);
    CHECK(readImage(reg, other).status.ok());
    // 很小的图先放大。
    g_fake = Fake{};
    CHECK(readImage(reg, black(100, 20)).status.ok());
    CHECK(g_fake.det_shapes == (std::vector<std::vector<std::int64_t>>{{1, 3, 64, 320}}));
    // 很长的图也不超过上限。
    g_fake = Fake{};
    CHECK(readImage(reg, black(4000, 10)).status.ok());
    CHECK(g_fake.det_shapes == (std::vector<std::vector<std::int64_t>>{{1, 3, 32, 1280}}));
}

void testErrors(const oi::Registry& reg) {
    const auto fails = [&](const oi::Params& params, const std::string& expect,
                           const std::string& op = "read.ocr") {
        const oi::Status st = initOnly(reg, params, op);
        if (st.ok() || !contains(st.message(), expect)) {
            ++g_failures;
            std::cerr << "expected an error with '" << expect << "', got '" << st.message()
                      << "'\n";
        }
    };
    fails(customParams({{"layout", std::string("column")}}), "'layout'");
    fails(customParams({{"min_score", 1.5}}), "'min_score' must be in [0, 1]");
    fails(customParams({{"dot_pitch", -1.0}}), "'dot_pitch' must be in [0, 100]");
    fails(customParams({{"width", -5.0}}), "'width'");
    fails(customParams({{"width", std::string("5")}}), "'width' must be a number");
    fails(customParams({{"max_side", std::int64_t{100}}}), "'max_side'");
    fails(customParams({{"read_flipped", std::int64_t{1}}}),
          "'read_flipped' must be true or false");
    fails(customParams({{"pose_index", std::int64_t{-1}}}), "'pose_index'", "read.ocr_fixtured");
    fails({{"model", std::string("huge")}}, "'model'");
    fails({{"model", std::string("custom")}}, "'det_model_path' is required");
    fails({{"model", std::string("custom")}, {"layout", std::string("line")}},
          "'rec_model_path' is required");
    fails(customParams({{"backend", std::string("infer.none")}}), "infer.none");
    // 两个模型给反了。
    oi::Params swapped = customParams();
    std::swap(swapped["det_model_path"], swapped["rec_model_path"]);
    fails(swapped, "task must be \"text_detect\"");

    writeModel("rec_gpl", "text_recognize", "fit_height", "[\"\", \"A\"]", "GPL-3.0-only");
    fails(customParams({{"rec_model_path", modelPath("rec_gpl")}}), "closed-source commercial use");
    writeModel("rec_short", "text_recognize", "fit_height", "[\"\", \"A\"]");
    fails(customParams({{"rec_model_path", modelPath("rec_short")}}), "classes");

    g_fake = Fake{};
    g_fake.load_status = {oi::StatusCode::kInternal, "cannot load"};
    fails(customParams(), "cannot load");
    g_fake = Fake{};

    auto op = reg.create("read.ocr");
    CHECK(op != nullptr);
    if (op) {
        CHECK(op->init(customParams()).code() == oi::StatusCode::kFailedPrecondition);  // 没有宿主
        oi::Context ctx;
        CHECK(op->run(ctx, {"i"}, {"a", "b", "c"}).code() == oi::StatusCode::kFailedPrecondition);
    }
    cv::Mat img = black(300, 100);
    drawLine(&img, "A", {150, 50});
    g_fake.wrong_output = true;
    CHECK(readImage(reg, img).status.code() == oi::StatusCode::kInternal);
    CHECK(readImage(reg, img, {{"layout", std::string("line")}}).status.code() ==
          oi::StatusCode::kInternal);
    g_fake = Fake{};
}

}  // namespace

int main() {
    std::random_device rd;
    g_dir = fs::temp_directory_path() /
            fs::u8path(u8"oi_读文字测试_" + std::to_string(rd()) + "_" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::string classes = "[";
    for (std::size_t i = 0; i < kClasses.size(); ++i) {
        classes += (i ? ", \"" : "\"") + kClasses[i] + "\"";
    }
    writeModel("det", "text_detect", "keep_ratio", "[\"text\"]");
    writeModel("rec", "text_recognize", "fit_height", classes + "]");

    oi::Registry reg;
    CHECK(reg.addBackend(makeFakeBackend).ok());
    oi::PluginLoader loader;
    const oi::Status st = loader.load(OI_READ_OCR_PLUGIN_PATH, reg);
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(st.ok());

    testInfo(reg);
    testLinesInOrder(reg);
    testDirections(reg);
    testRegion(reg);
    testFixtured(reg);
    testSingleLine(reg);
    testCharset(reg);
    testDotPitch(reg);
    testFixedShapes(reg);
    testPixelTypes(reg);
    testErrors(reg);

    std::error_code ec;
    fs::remove_all(g_dir, ec);
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
