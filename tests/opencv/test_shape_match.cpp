// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 亚像素形状匹配插件（locate.shape_match）单元测试：
// 在内存中解析合成非对称零件图像（不提交任何图片文件），通过插件加载器动态加载插件，
// 验证已知亚像素平移与旋转下的定位误差 < 0.1 像素、角度误差 < 0.1°，并验证多目标与错误处理。

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <sstream>
#include <string>
#include <vector>

#include "oi/cv_bridge.h"
#include "oi/cv_imgio.h"
#include "oi/plugin_loader.h"

namespace {

constexpr double kPi = 3.14159265358979323846;

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

// 计算两点之间带符号的最小角度差（度），结果落在 [-180, 180]。
double angleDiffDeg(double a, double b) {
    double d = std::fmod(a - b + 180.0, 360.0);
    if (d < 0.0) d += 360.0;
    return d - 180.0;
}

// 轴对齐矩形的有符号距离函数（内部为负、外部为正）。
double sdfBox(double x, double y, double cx, double cy, double hx, double hy) {
    const double dx = std::abs(x - cx) - hx;
    const double dy = std::abs(y - cy) - hy;
    const double outside = std::hypot(std::max(dx, 0.0), std::max(dy, 0.0));
    const double inside = std::min(std::max(dx, dy), 0.0);
    return outside + inside;
}

// 圆的有符号距离函数（内部为负、外部为正）。
double sdfCircle(double x, double y, double cx, double cy, double r) {
    return std::hypot(x - cx, y - cy) - r;
}

// 解析定义非对称工业零件（带通孔与定位缺口的 L 形件）的有符号距离函数，
// 保证 0°~360° 具有唯一位姿且在各方向都有清晰的高对比度边缘。
double sdfAsymmetricPart(double u, double v) {
    // 水平臂与垂直臂组成 L 形主体
    const double horiz = sdfBox(u, v, -4.0, 14.0, 34.0, 14.0);
    const double vert = sdfBox(u, v, -22.0, -8.0, 16.0, 34.0);
    double d = std::min(horiz, vert);
    // 右端小凸耳增强方向区分度
    const double tab = sdfBox(u, v, 32.0, 8.0, 8.0, 8.0);
    d = std::min(d, tab);
    // 挖掉一个圆形通孔（布尔差集）
    const double hole = sdfCircle(u, v, -22.0, -20.0, 8.0);
    d = std::max(d, -hole);
    // 挖掉一个矩形定位缺口
    const double notch = sdfBox(u, v, 6.0, 26.0, 8.0, 6.0);
    d = std::max(d, -notch);
    return d;
}

struct TargetSpec {
    double cx = 0.0;
    double cy = 0.0;
    double angle_deg = 0.0;  // OpenCV 约定：图像坐标系下逆时针为正
    double scale = 1.0;
};

// 用解析抗锯齿（平滑边缘过渡）渲染包含若干个非对称零件的 8 位灰度合成图像。
cv::Mat renderSyntheticScene(int width, int height, const std::vector<TargetSpec>& targets) {
    constexpr double kBg = 30.0;
    constexpr double kFg = 225.0;
    cv::Mat img(height, width, CV_8UC1);

    for (int y = 0; y < height; ++y) {
        auto* row = img.ptr<std::uint8_t>(y);
        for (int x = 0; x < width; ++x) {
            double cov = 0.0;
            for (const auto& t : targets) {
                const double rad = t.angle_deg * kPi / 180.0;
                const double cos_a = std::cos(rad);
                const double sin_a = std::sin(rad);
                const double dx = static_cast<double>(x) - t.cx;
                const double dy = static_cast<double>(y) - t.cy;
                // 逆映射回零件局部坐标系（与 cv::getRotationMatrix2D 互逆）
                const double u = (cos_a * dx - sin_a * dy) / t.scale;
                const double v = (sin_a * dx + cos_a * dy) / t.scale;
                // 把局部 SDF 换算为图像像素单位的距离，以 1 像素宽平滑抗锯齿
                const double dist_px = sdfAsymmetricPart(u, v) * t.scale;
                const double c = std::clamp(0.5 - dist_px, 0.0, 1.0);
                cov = std::max(cov, c);
            }
            const double val = kBg + (kFg - kBg) * cov;
            row[x] = static_cast<std::uint8_t>(std::lround(std::clamp(val, 0.0, 255.0)));
        }
    }
    return img;
}

// 封装临时测试目录的 RAII 守卫，保证测试退出时清理所有临时模板图。
class TempTestDir {
public:
    explicit TempTestDir(const std::string& utf8_name)
        : dir_(std::filesystem::temp_directory_path() / std::filesystem::u8path(utf8_name)) {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
        ok_ = std::filesystem::create_directories(dir_, ec);
    }
    ~TempTestDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }
    bool ok() const { return ok_; }
    std::string fileUtf8(const std::string& utf8_filename) const {
        return (dir_ / std::filesystem::u8path(utf8_filename)).u8string();
    }

private:
    std::filesystem::path dir_;
    bool ok_ = false;
};

void testMetadataAndErrorHandling(oi::Registry& reg) {
    auto op = reg.create("locate.shape_match");
    CHECK(op != nullptr);
    if (!op) return;

    const oi::OperatorInfo info = op->info();
    CHECK(info.name == "locate.shape_match");
    CHECK(info.license ==
          "Apache-2.0 AND BSD-2-Clause AND BSD-3-Clause AND MIT AND Zlib AND MPL-2.0 AND "
          "libpng-2.0 AND IJG");
    CHECK(info.inputs.size() == 1 && info.inputs[0].type == "Image");
    CHECK(info.outputs.size() == 1 && info.outputs[0].type == "std::vector<Pose2D>");

    // 未 init 直接 run 应返回 kFailedPrecondition
    oi::Context ctx;
    CHECK(op->run(ctx, {"cam.image"}, {"locate.poses"}).code() ==
          oi::StatusCode::kFailedPrecondition);

    // 缺少或不存在的模板路径应报错
    CHECK(op->init({}).code() == oi::StatusCode::kInvalidArgument);
    CHECK(op->init({{"template_path", std::string("/nonexistent/openinspect_missing_tmpl.bmp")}})
              .code() == oi::StatusCode::kNotFound);

    // 非法角度范围与非法得分阈值应报错
    CHECK(
        op->init(
              {{"template_path", std::string("x.bmp")}, {"angle_min", 30.0}, {"angle_max", -30.0}})
            .code() == oi::StatusCode::kInvalidArgument);
    CHECK(op->init({{"template_path", std::string("x.bmp")}, {"min_score", 1.5}}).code() ==
          oi::StatusCode::kInvalidArgument);
}

void testSingleTargetSubpixelAccuracy(oi::Registry& reg, const std::string& tmpl_path) {
    auto op = reg.create("locate.shape_match");
    CHECK(op != nullptr);
    if (!op) return;

    const oi::Status init_st = op->init({
        {"template_path", tmpl_path},
        {"angle_min", -45.0},
        {"angle_max", 45.0},
        {"angle_step", 5.0},
        {"scale_min", 1.0},
        {"scale_max", 1.0},
        {"min_score", 0.7},
        {"max_matches", std::int64_t{1}},
    });
    if (!init_st.ok()) std::cerr << "init failed: " << init_st.message() << "\n";
    CHECK(init_st.ok());
    if (!init_st.ok()) return;

    // 测试组 1：非 16 倍数尺寸（405x357）+ 亚像素平移 + 非网格正旋转角
    // 测试组 2：亚像素平移 + 非网格负旋转角
    const std::vector<TargetSpec> cases = {
        {213.37, 174.68, 17.35, 1.0},
        {168.72, 192.24, -28.62, 1.0},
    };
    const std::vector<cv::Size> sizes = {
        {405, 357},
        {384, 352},
    };

    for (std::size_t idx = 0; idx < cases.size(); ++idx) {
        const TargetSpec& gt = cases[idx];
        cv::Mat scene_mat = renderSyntheticScene(sizes[idx].width, sizes[idx].height, {gt});
        oi::Image scene_img;
        CHECK(oi::fromMat(scene_mat, &scene_img).ok());

        oi::Context ctx;
        ctx.set("cam.image", scene_img);
        const oi::Status run_st = op->run(ctx, {"cam.image"}, {"locate.poses"});
        if (!run_st.ok()) std::cerr << "run failed: " << run_st.message() << "\n";
        CHECK(run_st.ok());

        const auto* poses = ctx.get<std::vector<oi::Pose2D>>("locate.poses");
        CHECK(poses != nullptr && poses->size() == 1);
        if (!poses || poses->empty()) continue;

        const oi::Pose2D& p = poses->front();
        const double err_x = std::abs(p.x_px - gt.cx);
        const double err_y = std::abs(p.y_px - gt.cy);
        const double err_pos = std::hypot(err_x, err_y);
        const double err_ang = std::abs(angleDiffDeg(p.angle_deg, gt.angle_deg));
        std::cout << "case " << idx << ": gt=(" << gt.cx << ", " << gt.cy << ", " << gt.angle_deg
                  << " deg) got=(" << p.x_px << ", " << p.y_px << ", " << p.angle_deg
                  << " deg) err_pos=" << err_pos << " px, err_ang=" << err_ang
                  << " deg, score=" << p.score << "\n";
        CHECK(err_pos < 0.1);
        CHECK(err_ang < 0.1);
        CHECK(p.score >= 0.7 && p.score <= 1.0);
        CHECK(!p.has_physical);
    }

    // 验证 3 通道 BGR 输入图像同样能高精度定位
    const TargetSpec gt_bgr{201.43, 165.81, 11.28, 1.0};
    cv::Mat gray_mat = renderSyntheticScene(384, 352, {gt_bgr});
    cv::Mat bgr_mat;
    cv::cvtColor(gray_mat, bgr_mat, cv::COLOR_GRAY2BGR);
    oi::Image bgr_img;
    CHECK(oi::fromMat(bgr_mat, &bgr_img).ok());

    oi::Context ctx;
    ctx.set("cam.image", bgr_img);
    CHECK(op->run(ctx, {"cam.image"}, {"locate.poses"}).ok());
    const auto* poses = ctx.get<std::vector<oi::Pose2D>>("locate.poses");
    CHECK(poses != nullptr && poses->size() == 1);
    if (poses && !poses->empty()) {
        const oi::Pose2D& p = poses->front();
        const double err_pos = std::hypot(p.x_px - gt_bgr.cx, p.y_px - gt_bgr.cy);
        const double err_ang = std::abs(angleDiffDeg(p.angle_deg, gt_bgr.angle_deg));
        std::cout << "bgr case: err_pos=" << err_pos << " px, err_ang=" << err_ang << " deg\n";
        CHECK(err_pos < 0.1);
        CHECK(err_ang < 0.1);
    }
}

void testMultiTargetAndScale(oi::Registry& reg, const std::string& tmpl_path) {
    // 多目标检测与 NMS
    {
        auto op = reg.create("locate.shape_match");
        CHECK(op != nullptr);
        if (!op) return;
        CHECK(op->init({
                           {"template_path", tmpl_path},
                           {"angle_min", -30.0},
                           {"angle_max", 30.0},
                           {"angle_step", 5.0},
                           {"min_score", 0.7},
                           {"max_matches", std::int64_t{2}},
                       })
                  .ok());

        const std::vector<TargetSpec> gts = {
            {145.40, 162.75, 12.30, 1.0},
            {368.65, 157.20, -21.45, 1.0},
        };
        cv::Mat scene_mat = renderSyntheticScene(512, 320, gts);
        oi::Image scene_img;
        CHECK(oi::fromMat(scene_mat, &scene_img).ok());

        oi::Context ctx;
        ctx.set("cam.image", scene_img);
        CHECK(op->run(ctx, {"cam.image"}, {"locate.poses"}).ok());
        const auto* poses = ctx.get<std::vector<oi::Pose2D>>("locate.poses");
        CHECK(poses != nullptr && poses->size() == 2);
        if (poses && poses->size() == 2) {
            for (const auto& gt : gts) {
                double best_pos = 1e9;
                double best_ang = 1e9;
                for (const auto& p : *poses) {
                    const double d = std::hypot(p.x_px - gt.cx, p.y_px - gt.cy);
                    if (d < best_pos) {
                        best_pos = d;
                        best_ang = std::abs(angleDiffDeg(p.angle_deg, gt.angle_deg));
                    }
                }
                std::cout << "multi target: err_pos=" << best_pos << " px, err_ang=" << best_ang
                          << " deg\n";
                CHECK(best_pos < 0.1);
                CHECK(best_ang < 0.1);
            }
        }
    }

    // 缩放范围匹配验证
    {
        auto op = reg.create("locate.shape_match");
        CHECK(op != nullptr);
        if (!op) return;
        CHECK(op->init({
                           {"template_path", tmpl_path},
                           {"angle_min", -15.0},
                           {"angle_max", 15.0},
                           {"angle_step", 5.0},
                           {"scale_min", 0.9},
                           {"scale_max", 1.1},
                           {"scale_step", 0.1},
                           {"min_score", 0.7},
                           {"max_matches", std::int64_t{1}},
                       })
                  .ok());

        const TargetSpec gt{210.45, 175.60, 8.40, 1.1};
        cv::Mat scene_mat = renderSyntheticScene(416, 352, {gt});
        oi::Image scene_img;
        CHECK(oi::fromMat(scene_mat, &scene_img).ok());

        oi::Context ctx;
        ctx.set("cam.image", scene_img);
        CHECK(op->run(ctx, {"cam.image"}, {"locate.poses"}).ok());
        const auto* poses = ctx.get<std::vector<oi::Pose2D>>("locate.poses");
        CHECK(poses != nullptr && poses->size() == 1);
        if (poses && !poses->empty()) {
            const oi::Pose2D& p = poses->front();
            const double err_pos = std::hypot(p.x_px - gt.cx, p.y_px - gt.cy);
            const double err_ang = std::abs(angleDiffDeg(p.angle_deg, gt.angle_deg));
            std::cout << "scale case: scale=" << p.scale << ", err_pos=" << err_pos
                      << " px, err_ang=" << err_ang << " deg\n";
            CHECK(std::abs(p.scale - 1.1) < 0.05);
            CHECK(err_pos < 0.1);
            CHECK(err_ang < 0.1);
        }
    }
}

// 目标靠近图像边缘（左上角与右下角），局部 ROI 被图像边界裁剪一部分时，仍能亚像素精修，
// 同时验证正常 run() 期间不往标准输出打印任何计时信息。
void testNearImageBoundaryAndSilentStdout(oi::Registry& reg, const std::string& tmpl_path) {
    auto op = reg.create("locate.shape_match");
    CHECK(op != nullptr);
    if (!op) return;
    CHECK(op->init({
                       {"template_path", tmpl_path},
                       {"angle_min", -30.0},
                       {"angle_max", 30.0},
                       {"angle_step", 5.0},
                       {"min_score", 0.7},
                       {"max_matches", std::int64_t{1}},
                   })
              .ok());

    struct BoundaryCase {
        const char* label;
        int width;
        int height;
        TargetSpec gt;
    };
    // 模板尺寸 160x160，未裁剪 ROI 半宽超过 100 像素；以下两个目标中心距边缘均不足 65 像素，
    // 必然触发 ROI 在左上边界（x0=0, y0=0）或右下边界（x1=cols, y1=rows）被裁剪。
    const std::vector<BoundaryCase> cases = {
        {"top-left", 384, 352, {56.35, 62.72, 13.45, 1.0}},
        {"bottom-right", 389, 357, {332.65, 296.28, -19.35, 1.0}},
    };

    for (const auto& bc : cases) {
        cv::Mat scene_mat = renderSyntheticScene(bc.width, bc.height, {bc.gt});
        oi::Image scene_img;
        CHECK(oi::fromMat(scene_mat, &scene_img).ok());

        oi::Context ctx;
        ctx.set("cam.image", scene_img);

        // 捕获 run() 期间的标准输出，确认不会打印 line2Dup 计时信息。
        std::ostringstream captured;
        std::streambuf* prev_buf = std::cout.rdbuf(captured.rdbuf());
        const oi::Status run_st = op->run(ctx, {"cam.image"}, {"locate.poses"});
        std::cout.rdbuf(prev_buf);

        CHECK(run_st.ok());
        CHECK(captured.str().empty());
        if (!captured.str().empty()) {
            std::cerr << "unexpected stdout during run(): [" << captured.str() << "]\n";
        }

        const auto* poses = ctx.get<std::vector<oi::Pose2D>>("locate.poses");
        CHECK(poses != nullptr && poses->size() == 1);
        if (poses && !poses->empty()) {
            const oi::Pose2D& p = poses->front();
            const double err_pos = std::hypot(p.x_px - bc.gt.cx, p.y_px - bc.gt.cy);
            const double err_ang = std::abs(angleDiffDeg(p.angle_deg, bc.gt.angle_deg));
            std::cout << "boundary " << bc.label << ": err_pos=" << err_pos
                      << " px, err_ang=" << err_ang << " deg, score=" << p.score << "\n";
            CHECK(err_pos < 0.1);
            CHECK(err_ang < 0.1);
        }
    }
}

}  // namespace

int main() {
    oi::Registry reg;
    oi::PluginLoader loader;
    const oi::Status load_st = loader.load(OI_SHAPE_MATCH_PLUGIN_PATH, reg);
    if (!load_st.ok()) {
        std::cerr << "failed to load plugin: " << load_st.message() << "\n";
    }
    CHECK(load_st.ok());
    if (!load_st.ok()) return g_failures;

    // 合成 160x160 模板图（零件中心精确位于 (80.0, 80.0)，与 getRotationMatrix2D 中心一致）
    const cv::Mat tmpl_mat = renderSyntheticScene(160, 160, {{80.0, 80.0, 0.0, 1.0}});
    TempTestDir temp_dir("oi_形状匹配测试");
    CHECK(temp_dir.ok());
    if (!temp_dir.ok()) return g_failures;

    // 使用中文 UTF-8 路径保存 PNG 模板，覆盖 PNG 解码与跨平台中文路径读取
    const std::string png_tmpl_path = temp_dir.fileUtf8("模板_零件.png");
    CHECK(oi::writeImageFile(png_tmpl_path, tmpl_mat).ok());

    testMetadataAndErrorHandling(reg);
    testSingleTargetSubpixelAccuracy(reg, png_tmpl_path);
    testMultiTargetAndScale(reg, png_tmpl_path);
    testNearImageBoundaryAndSilentStdout(reg, png_tmpl_path);

    // 验证 BMP 与 JPEG 模板同样可通过 oi::readImageFile 正常加载并匹配
    for (const std::string& name : {std::string("模板_零件.bmp"), std::string("模板_零件.jpg")}) {
        const std::string path = temp_dir.fileUtf8(name);
        CHECK(oi::writeImageFile(path, tmpl_mat).ok());
        auto op = reg.create("locate.shape_match");
        CHECK(op != nullptr);
        if (!op) continue;
        CHECK(op->init({{"template_path", path},
                        {"angle_min", -10.0},
                        {"angle_max", 10.0},
                        {"angle_step", 5.0},
                        {"min_score", 0.7}})
                  .ok());
        const TargetSpec gt{200.35, 170.62, 6.25, 1.0};
        cv::Mat scene_mat = renderSyntheticScene(384, 352, {gt});
        oi::Image scene_img;
        CHECK(oi::fromMat(scene_mat, &scene_img).ok());
        oi::Context ctx;
        ctx.set("cam.image", scene_img);
        CHECK(op->run(ctx, {"cam.image"}, {"locate.poses"}).ok());
        const auto* poses = ctx.get<std::vector<oi::Pose2D>>("locate.poses");
        CHECK(poses != nullptr && poses->size() == 1);
        if (poses && !poses->empty()) {
            const double err_pos =
                std::hypot(poses->front().x_px - gt.cx, poses->front().y_px - gt.cy);
            const double err_ang = std::abs(angleDiffDeg(poses->front().angle_deg, gt.angle_deg));
            std::cout << "format " << name << ": err_pos=" << err_pos << " px, err_ang=" << err_ang
                      << " deg\n";
            CHECK(err_pos < 0.1);
            CHECK(err_ang < 0.1);
        }
    }

    std::cout << "locate.shape_match: " << (g_failures == 0 ? "all tests passed" : "FAILED") << " ("
              << g_failures << " failures)\n";
    return g_failures;
}
