// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli calibrate 的测试：按已知的相机合成棋盘格图片（不提交图片），标定后检查精度，
// 再通过命令行入口跑一遍（图片写成 PNG，路径带中文）。退出码 = 失败的检查数。
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <random>
#include <string>
#include <system_error>
#include <vector>

#include "calibrate.h"
#include "oi/calibration.h"
#include "oi/cv_imgio.h"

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

constexpr double kPi = 3.14159265358979323846;
// 任务单 006 的验收条件：视野约 100 mm、约 0.05 mm/像素。相机 2048x1536、焦距约 1600 像素，
// 在 80 mm 处正好约 0.05 mm/像素、视野约 102 x 77 mm。标定板 11x8 个内角点、格子 5 mm。
const oi::cli::ChessboardSpec kBoard{11, 8, 5.0};
constexpr float kWhite = 210.0f;
constexpr float kBlack = 40.0f;

// R = Rz·Ry·Rx（角度），按行存放。
std::array<double, 9> rotationXYZ(double ax_deg, double ay_deg, double az_deg) {
    const double ax = ax_deg * kPi / 180.0, ay = ay_deg * kPi / 180.0, az = az_deg * kPi / 180.0;
    const double cx = std::cos(ax), sx = std::sin(ax), cy = std::cos(ay), sy = std::sin(ay),
                 cz = std::cos(az), sz = std::sin(az);
    return {cz * cy,
            cz * sy * sx - sz * cx,
            cz * sy * cx + sz * sx,
            sz * cy,
            sz * sy * sx + cz * cx,
            sz * sy * cx - cz * sx,
            -sy,
            cy * sx,
            cy * cx};
}

// 真实的相机：2048x1536，焦距约 1600 像素，桶形畸变。
oi::CameraCalibration truthCamera() {
    oi::CameraCalibration c;
    c.image_width = 2048;
    c.image_height = 1536;
    c.fx = 1600.0;
    c.fy = 1598.5;
    c.cx = 1029.3;
    c.cy = 765.8;
    c.distortion = {-0.12, 0.09, 0.0006, -0.0004, -0.02};
    return c;
}

struct Pose {
    double ax, ay, az;  // 绕 x、y、z 轴的转角（度）
    double nx, ny;      // 标定板中心在图像里的归一化坐标
    double z;           // 标定板中心的深度（毫米）
};

// 把标定板放到给定位姿：标定板就是这一张图的“测量平面”。
oi::CameraCalibration withPose(const oi::CameraCalibration& cam, const Pose& p) {
    oi::CameraCalibration c = cam;
    c.rotation = rotationXYZ(p.ax, p.ay, p.az);
    const double bx = (kBoard.cols - 1) * kBoard.square_mm / 2.0;
    const double by = (kBoard.rows - 1) * kBoard.square_mm / 2.0;
    const auto& r = c.rotation;
    c.translation = {p.z * p.nx - (r[0] * bx + r[1] * by), p.z * p.ny - (r[3] * bx + r[4] * by),
                     p.z - (r[6] * bx + r[7] * by)};
    return c;
}

// 标定板：内角点 (c, r) 在 (c·s, r·s)。格子 (i, j) 是 [i·s, (i+1)·s] x [j·s, (j+1)·s]，
// i 从 -1 到 cols-1、j 从 -1 到 rows-1，i + j 为偶数的是黑格；标定板外面是白色。
bool isBlackSquare(int i, int j) {
    if (i < -1 || i > kBoard.cols - 1 || j < -1 || j > kBoard.rows - 1) return false;
    return std::abs(i + j) % 2 == 0;
}

struct Pt {
    double x;
    double y;
};

// 用半平面 a·x + b·y + c >= 0 裁剪凸多边形，返回裁剪后的顶点数。
int clipHalfPlane(const Pt* in, int n, Pt* out, double a, double b, double c) {
    int m = 0;
    for (int k = 0; k < n; ++k) {
        const Pt& p = in[k];
        const Pt& q = in[(k + 1) % n];
        const double dp = a * p.x + b * p.y + c;
        const double dq = a * q.x + b * q.y + c;
        if (dp >= 0) out[m++] = p;
        if ((dp >= 0) != (dq >= 0)) {
            const double t = dp / (dp - dq);
            out[m++] = {p.x + t * (q.x - p.x), p.y + t * (q.y - p.y)};
        }
    }
    return m;
}

double polygonArea(const Pt* v, int n) {
    double twice = 0.0;
    for (int k = 0; k < n; ++k) {
        const Pt& p = v[k];
        const Pt& q = v[(k + 1) % n];
        twice += p.x * q.y - q.x * p.y;
    }
    return std::fabs(twice) / 2.0;
}

// 像素在标定板上覆盖的四边形里黑色所占的比例：逐个与黑格求交（多边形裁剪）算面积。
double blackFraction(const std::array<Pt, 4>& quad) {
    const double s = kBoard.square_mm;
    double min_x = quad[0].x, max_x = quad[0].x, min_y = quad[0].y, max_y = quad[0].y;
    for (const Pt& p : quad) {
        min_x = std::fmin(min_x, p.x);
        max_x = std::fmax(max_x, p.x);
        min_y = std::fmin(min_y, p.y);
        max_y = std::fmax(max_y, p.y);
    }
    double black = 0.0;
    for (int j = static_cast<int>(std::floor(min_y / s));
         j <= static_cast<int>(std::floor(max_y / s)); ++j) {
        for (int i = static_cast<int>(std::floor(min_x / s));
             i <= static_cast<int>(std::floor(max_x / s)); ++i) {
            if (!isBlackSquare(i, j)) continue;
            // 四边形裁剪 4 次最多 8 个顶点。
            Pt a[12];
            Pt b[12];
            int n = clipHalfPlane(quad.data(), 4, a, 1, 0, -i * s);
            n = clipHalfPlane(a, n, b, -1, 0, (i + 1) * s);
            n = clipHalfPlane(b, n, a, 0, 1, -j * s);
            n = clipHalfPlane(a, n, b, 0, -1, (j + 1) * s);
            if (n >= 3) black += polygonArea(b, n);
        }
    }
    const double total = polygonArea(quad.data(), 4);
    return total > 0.0 ? std::fmin(1.0, black / total) : 0.0;
}

// 渲染一张图片：每个像素的值按它覆盖的标定板区域里黑白面积的比例计算（精确的面积，没有子像素
// 采样带来的台阶），再加一点模糊和噪声。像素角点的标定板坐标每隔 kGrid 个像素用 pixelToPlane
// 精确换算一次，中间双线性插值（误差小于 0.001 像素），这样 Debug 版也跑得快。
cv::Mat render(const oi::CameraCalibration& cam, int seed) {
    constexpr int kGrid = 4;  // 图像宽高必须是它的整数倍
    const int w = cam.image_width;
    const int h = cam.image_height;
    const int gw = w / kGrid + 1;
    const int gh = h / kGrid + 1;
    std::vector<Pt> nodes(static_cast<std::size_t>(gw) * static_cast<std::size_t>(gh));
    std::vector<char> node_ok(nodes.size());
    for (int gj = 0; gj < gh; ++gj) {
        for (int gi = 0; gi < gw; ++gi) {
            oi::Point2D mm;
            const std::size_t k = static_cast<std::size_t>(gj) * gw + gi;
            const bool ok = oi::pixelToPlane(cam, {gi * kGrid - 0.5, gj * kGrid - 0.5}, &mm);
            node_ok[k] = ok;
            nodes[k] = {mm.x, mm.y};
        }
    }
    // 角点 (i, j) 位于像素坐标 (i - 0.5, j - 0.5)，是像素 (i, j) 的左上角。
    // 每个角点记下标定板坐标、所在格子的编号和是否有效（热循环里用裸指针，Debug 版也快）。
    const double s = kBoard.square_mm;
    const std::size_t cw = static_cast<std::size_t>(w) + 1;
    std::vector<Pt> corners(cw * (static_cast<std::size_t>(h) + 1));
    std::vector<int> cells(corners.size() * 2);
    std::vector<char> corner_ok(corners.size());
    Pt* const cp = corners.data();
    int* const cell = cells.data();
    char* const ok = corner_ok.data();
    const Pt* const np = nodes.data();
    const char* const nok = node_ok.data();
    for (int j = 0; j <= h; ++j) {
        const int gj = std::min(j / kGrid, gh - 2);
        const double fy = static_cast<double>(j - gj * kGrid) / kGrid;
        for (int i = 0; i <= w; ++i) {
            const int gi = std::min(i / kGrid, gw - 2);
            const double fx = static_cast<double>(i - gi * kGrid) / kGrid;
            const std::size_t n00 = static_cast<std::size_t>(gj) * gw + gi;
            const std::size_t n01 = n00 + static_cast<std::size_t>(gw);
            const double w00 = (1 - fx) * (1 - fy);
            const double w10 = fx * (1 - fy);
            const double w01 = (1 - fx) * fy;
            const double w11 = fx * fy;
            const std::size_t k = static_cast<std::size_t>(j) * cw + i;
            cp[k].x = w00 * np[n00].x + w10 * np[n00 + 1].x + w01 * np[n01].x + w11 * np[n01 + 1].x;
            cp[k].y = w00 * np[n00].y + w10 * np[n00 + 1].y + w01 * np[n01].y + w11 * np[n01 + 1].y;
            cell[2 * k] = static_cast<int>(std::floor(cp[k].x / s));
            cell[2 * k + 1] = static_cast<int>(std::floor(cp[k].y / s));
            ok[k] = nok[n00] && nok[n00 + 1] && nok[n01] && nok[n01 + 1];
        }
    }
    cv::Mat img(h, w, CV_32F, cv::Scalar(kWhite));
    for (int v = 0; v < h; ++v) {
        float* row = img.ptr<float>(v);
        for (int u = 0; u < w; ++u) {
            const std::size_t k00 = static_cast<std::size_t>(v) * cw + u;
            const std::size_t k10 = k00 + 1;
            const std::size_t k01 = k00 + cw;
            const std::size_t k11 = k01 + 1;
            if (!ok[k00] || !ok[k10] || !ok[k01] || !ok[k11]) continue;
            // 四个角在同一个格子里：整个像素都在这个格子里（格子和像素的覆盖区域都是凸的）。
            const int ci = cell[2 * k00];
            const int cj = cell[2 * k00 + 1];
            const bool same = cell[2 * k10] == ci && cell[2 * k01] == ci && cell[2 * k11] == ci &&
                              cell[2 * k10 + 1] == cj && cell[2 * k01 + 1] == cj &&
                              cell[2 * k11 + 1] == cj;
            double black = 0.0;
            if (same) {
                black = isBlackSquare(ci, cj) ? 1.0 : 0.0;
            } else {
                black = blackFraction({cp[k00], cp[k10], cp[k11], cp[k01]});
            }
            row[u] = static_cast<float>(kWhite - (kWhite - kBlack) * black);
        }
    }
    cv::GaussianBlur(img, img, cv::Size(0, 0), 0.7);
    cv::Mat noise(h, w, CV_32F);
    cv::RNG rng(static_cast<std::uint64_t>(seed));
    rng.fill(noise, cv::RNG::NORMAL, 0.0, 1.0);
    img += noise;
    cv::Mat out;
    img.convertTo(out, CV_8U);
    return out;
}

// 覆盖整个视野的 12 个姿态（含转 90° 和 180° 的），外加一张几乎正对的平面图片。
const std::vector<Pose> kViews = {
    {0, 0, 0, 0.0, 0.0, 80},       {20, 0, 5, -0.16, -0.12, 85},  {-20, 0, -5, 0.16, -0.12, 85},
    {0, 20, 10, -0.16, 0.12, 85},  {0, -20, -10, 0.16, 0.12, 85}, {15, 15, 30, 0.0, -0.14, 90},
    {-15, 15, -30, 0.0, 0.14, 90}, {15, -15, 90, -0.18, 0.0, 95}, {-15, -15, 180, 0.18, 0.0, 95},
    {25, 5, 45, 0.1, 0.1, 100},    {5, 25, -45, -0.1, -0.1, 100}, {-25, -5, 15, -0.12, 0.1, 78},
};
const Pose kPlanePose = {3, -2, 4, 0.02, -0.01, 80};

// 整个视野里像素换算到测量平面的最大误差（毫米）：同一个像素分别用真实标定和估计的标定换算后比较。
double worstPlaneError(const oi::CameraCalibration& truth, const oi::CameraCalibration& est) {
    double worst = 0.0;
    for (int v = 0; v <= truth.image_height; v += 8) {
        for (int u = 0; u <= truth.image_width; u += 8) {
            const oi::Point2D px{u - 0.5, v - 0.5};
            oi::Point2D expected;
            oi::Point2D mm;
            if (!oi::pixelToPlane(truth, px, &expected) || !oi::pixelToPlane(est, px, &mm)) {
                return 1e9;
            }
            worst = std::fmax(worst, std::hypot(mm.x - expected.x, mm.y - expected.y));
        }
    }
    return worst;
}

void testCalibrationAccuracy(const std::vector<cv::Mat>& images, const cv::Mat& plane,
                             const oi::CameraCalibration& truth_plane,
                             oi::CameraCalibration* result) {
    oi::cli::CalibrationViews views;
    views.images = images;
    views.plane_image = plane;
    views.plane_name = "plane";
    oi::cli::CalibrationReport report;
    const oi::Status st = oi::cli::calibrateChessboard(views, kBoard, result, &report);
    CHECK(st.ok());
    if (!st.ok()) {
        std::cerr << st.message() << "\n";
        return;
    }
    const double plane_error = worstPlaneError(truth_plane, *result);
    std::cout << "views " << report.views_used << ", rms " << report.rms_px << " px, plane rms "
              << report.plane_rms_px << " px, fx " << result->fx << ", fy " << result->fy << ", cx "
              << result->cx << ", cy " << result->cy << ", worst plane error " << plane_error
              << " mm\n";
    CHECK(report.views_used == static_cast<int>(images.size()) + 1);
    CHECK(report.skipped.empty());
    CHECK(report.rms_px < 0.1);
    CHECK(report.plane_rms_px < 0.1);
    CHECK(std::fabs(result->fx / truth_plane.fx - 1.0) < 0.003);
    CHECK(std::fabs(result->fy / truth_plane.fy - 1.0) < 0.003);
    CHECK(plane_error < 0.01);  // 任务单 006 的验收标准：换算误差 < 0.01 mm
}

// 平面图片里的标定板转了 180°：原点仍是离图像左上角近的内角点，所以平面坐标也跟着转 180°，
// 即估计的坐标 = (L - 真实坐标)，L 是首末两个内角点之间的距离。只在标定板范围内比较：这张图片里
// 标定板倾斜且偏在一边，离标定板远的地方误差会变大（整个视野约 0.02 mm）。
void testUpsideDownPlane(const std::vector<cv::Mat>& images, const oi::CameraCalibration& cam) {
    constexpr std::size_t kUpsideDown = 8;
    CHECK(kViews[kUpsideDown].az == 180.0);
    oi::cli::CalibrationViews views;
    for (std::size_t i = 0; i < images.size(); ++i) {
        if (i != kUpsideDown) views.images.push_back(images[i]);
    }
    views.plane_image = images[kUpsideDown];
    oi::CameraCalibration est;
    const oi::Status st = oi::cli::calibrateChessboard(views, kBoard, &est, nullptr);
    CHECK(st.ok());
    if (!st.ok()) return;
    const oi::CameraCalibration truth = withPose(cam, kViews[kUpsideDown]);
    const double lx = (kBoard.cols - 1) * kBoard.square_mm;
    const double ly = (kBoard.rows - 1) * kBoard.square_mm;
    double worst = 0.0;
    for (double y = 0.0; y <= ly; y += 0.5) {
        for (double x = 0.0; x <= lx; x += 0.5) {
            oi::Point2D px;
            oi::Point2D mm;
            if (!oi::planeToPixel(truth, {x, y}, &px) || !oi::pixelToPlane(est, px, &mm)) {
                worst = 1e9;
                continue;
            }
            worst = std::fmax(worst, std::hypot(mm.x - (lx - x), mm.y - (ly - y)));
        }
    }
    std::cout << "upside-down plane image: worst error on the board " << worst << " mm\n";
    CHECK(worst < 0.01);
}

void testCommandLine(const std::vector<cv::Mat>& images, const cv::Mat& plane,
                     const oi::CameraCalibration& expected) {
    std::random_device rd;
    const std::uint64_t nonce =
        (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd()) ^
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path dir =
        fs::temp_directory_path() / fs::u8path("oi_标定工具测试_" + std::to_string(nonce));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    std::vector<std::string> args = {"--board", "11x8", "--square", "5", "--camera-id", "相机1"};
    const std::string plane_path = (dir / fs::u8path("平面.png")).u8string();
    const std::string out_path = (dir / fs::u8path("相机1.calib.json")).u8string();
    CHECK(oi::writeImageFile(plane_path, plane).ok());
    args.insert(args.end(), {"--plane", plane_path, "--out", out_path});
    for (std::size_t i = 0; i < images.size(); ++i) {
        const std::string path = (dir / fs::u8path("图" + std::to_string(i) + ".png")).u8string();
        CHECK(oi::writeImageFile(path, images[i]).ok());
        args.push_back(path);
    }
    CHECK(kBoard.cols == 11 && kBoard.rows == 8 && kBoard.square_mm == 5.0);  // 与上面的参数一致
    CHECK(oi::cli::runCalibrateCommand(args) == 0);
    oi::CameraCalibration loaded;
    const oi::Status st = oi::loadCalibrationFile(out_path, &loaded);
    CHECK(st.ok());
    CHECK(loaded.camera_id == "相机1");
    // PNG 无损，结果应与直接用内存里的图片标定相同。
    CHECK(std::fabs(loaded.fx - expected.fx) < 1e-9 * expected.fx);
    CHECK(std::fabs(loaded.translation[2] - expected.translation[2]) < 1e-9);

    // 参数错误。
    CHECK(oi::cli::runCalibrateCommand({"--board", "11x8", "--square", "5"}) == 1);
    CHECK(oi::cli::runCalibrateCommand(
              {"--board", "11", "--square", "5", "--plane", plane_path, "--out", out_path}) == 1);
    CHECK(oi::cli::runCalibrateCommand({"--board", "11x8", "--square", "5", "--plane", plane_path,
                                        "--out", out_path, "--bogus"}) == 1);
    fs::remove_all(dir, ec);
}

void testErrors(const std::vector<cv::Mat>& images, const cv::Mat& plane) {
    oi::CameraCalibration out;
    oi::cli::CalibrationViews views;
    views.images = images;
    views.plane_image = plane;
    // 行列数相同的棋盘格方向不唯一，不接受。
    CHECK(!oi::cli::calibrateChessboard(views, {8, 8, 2.5}, &out, nullptr).ok());
    // 图片太少。
    views.images = {images[0]};
    const oi::Status few = oi::cli::calibrateChessboard(views, kBoard, &out, nullptr);
    CHECK(!few.ok() && few.message().find("at least 3") != std::string::npos);
    // 平面图片里没有棋盘格。
    views.images = images;
    views.plane_image = cv::Mat(plane.size(), CV_8U, cv::Scalar(128));
    views.plane_name = "blank.png";
    const oi::Status blank = oi::cli::calibrateChessboard(views, kBoard, &out, nullptr);
    CHECK(!blank.ok() && blank.message().find("blank.png") != std::string::npos);
    // 尺寸不一致。
    views.plane_image = plane;
    views.images.push_back(cv::Mat(100, 100, CV_8U, cv::Scalar(0)));
    CHECK(!oi::cli::calibrateChessboard(views, kBoard, &out, nullptr).ok());
}

}  // namespace

int main() {
    const oi::CameraCalibration cam = truthCamera();
    std::vector<cv::Mat> images;
    int seed = 1;
    for (const Pose& p : kViews) images.push_back(render(withPose(cam, p), seed++));
    const oi::CameraCalibration truth_plane = withPose(cam, kPlanePose);
    const cv::Mat plane = render(truth_plane, seed);

    oi::CameraCalibration result;
    testCalibrationAccuracy(images, plane, truth_plane, &result);
    testUpsideDownPlane(images, cam);
    testCommandLine(images, plane, result);
    testErrors(images, plane);
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
