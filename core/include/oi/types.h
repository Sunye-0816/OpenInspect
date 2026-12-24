// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 算子之间传递的共享数据结构。本文件是契约文件：
// 修改它就会改变插件 ABI（见 AGENTS.md 第 3 节）。
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace oi {

enum class PixelDepth : std::uint8_t { kU8, kU16, kF32 };

// 图像缓冲区。核心不依赖 OpenCV，插件内部用零拷贝的 cv::Mat 视图转换。
// 通道顺序与 OpenCV 相同：1 通道是灰度，3 通道按 B、G、R，4 通道按 B、G、R、A。
struct Image {
    std::shared_ptr<std::uint8_t[]> data;
    int width = 0;
    int height = 0;
    int channels = 1;
    PixelDepth depth = PixelDepth::kU8;
    std::size_t stride = 0;  // 每行字节数
    std::int64_t timestamp_ns = 0;
    std::string camera_id;
    std::string calibration_id;  // 标定数据的键；为空表示未标定

    bool empty() const { return !data || width <= 0 || height <= 0; }
    static std::size_t bytesPerSample(PixelDepth d) {
        return d == PixelDepth::kU8 ? 1 : (d == PixelDepth::kU16 ? 2 : 4);
    }
    static Image allocate(int w, int h, int c, PixelDepth d);
};

struct Point2D {
    double x = 0.0;
    double y = 0.0;
};

// 感兴趣区域（ROI）：正矩形、旋转矩形、多边形或掩膜。
struct Region {
    enum class Kind : std::uint8_t { kRect, kRotatedRect, kPolygon, kMask };
    Kind kind = Kind::kRect;
    // 矩形 / 旋转矩形：中心和宽高（像素）。旋转角（度）的方向与 Pose2D::angle_deg 相同，
    // 在图像上看逆时针为正；cv::RotatedRect 是顺时针为正，互相转换时角度要取反。
    double cx = 0.0, cy = 0.0, width = 0.0, height = 0.0, angle_deg = 0.0;
    std::vector<Point2D> polygon;  // 多边形
    Image mask;                    // U8 掩膜，0/255
};

// 二维位姿。像素坐标总有值；物理坐标只在图像已标定时有值。
// 像素坐标系与 OpenCV 相同：原点在左上角像素的中心，x 向右，y 向下。
struct Pose2D {
    // 参考点在图像中的亚像素坐标。参考点由各算子自己定义，并写进 OperatorInfo::summary，
    // 例如“模板图坐标 (宽/2, 高/2) 处的点”。
    double x_px = 0.0, y_px = 0.0;
    // 标定后的物理坐标（毫米），has_physical 为 true 时才有效。
    double x_mm = 0.0, y_mm = 0.0;
    bool has_physical = false;
    // 相对模板的旋转角（度）。在图像上看逆时针为正，与 cv::getRotationMatrix2D 相同。
    double angle_deg = 0.0;
    // 相对模板的缩放比例。
    double scale = 1.0;
    // 匹配得分，范围 0~1，越大越好。
    double score = 0.0;
};

struct Detection {
    int class_id = -1;
    std::string class_name;
    float confidence = 0.0f;
    // kRect 或 kRotatedRect。读码、OCR 的结果是 kRotatedRect，angle_deg 是内容“从左到右”的方向，
    // 范围 (-180, 180]：倒着的字是 180，不归一到 ±90。
    Region box;
    // 可选的实例掩膜：U8 单通道，0/255，只截取目标所在的那一块，不是整张图；
    // 没做分割或者没有目标像素时为空。mask 的像素 (u, v) 对应原图的像素 (mask_x + u, mask_y + v)。
    Image mask;
    int mask_x = 0;
    int mask_y = 0;
    // 目标的轮廓，原图像素坐标（和 Pose2D 相同），没有时为空。
    // 分割：掩膜的轮廓，外轮廓和孔都在里面，每条首尾不重复；填充时用奇偶规则。点数可能简化过，
    // 精确的形状以 mask 为准。
    // 读码、OCR：一条，四个角，从内容自己的左上角起，在图像上看顺时针排。
    std::vector<std::vector<Point2D>> contours;
    // 读出来的内容（读码、OCR），UTF-8；别的算子为空。这时 class_name 是码制（例如 "DataMatrix"）
    // 或者文字的种类。
    std::string text;
};

enum class Verdict : std::uint8_t { kUnknown, kPass, kFail };

struct Measurement {
    std::string name;
    double value = 0.0;
    std::string unit;  // "px"、"mm"、"deg" 等
    double lower = 0.0;
    double upper = 0.0;
    Verdict verdict = Verdict::kUnknown;
};

struct AnomalyResult {
    float score = 0.0f;  // 图像级异常分数
    Image heatmap;       // F32，与输入同尺寸或缩小后的尺寸
};

// 直线（找线的结果），用直线上的两个端点表示，方向从 p1 指向 p2。
struct Line2D {
    Point2D p1_px, p2_px;  // 图像像素坐标
    Point2D p1_mm, p2_mm;  // 测量平面上的毫米坐标，has_physical 为 true 时才有效
    bool has_physical = false;
    double rms = 0.0;  // 参与拟合的点到直线距离的均方根；has_physical 为 true 时是毫米，否则是像素
    double score = 0.0;  // 0~1：参与拟合的点数 / 卡尺数
};

// 圆（找圆的结果）。
struct Circle2D {
    Point2D center_px;  // 图像像素坐标
    double radius_px = 0.0;
    Point2D center_mm;  // 测量平面上的毫米坐标，has_physical 为 true 时才有效
    double radius_mm = 0.0;
    bool has_physical = false;
    double rms = 0.0;    // 参与拟合的点到圆周距离的均方根，单位同上
    double score = 0.0;  // 0~1：参与拟合的点数 / 卡尺数
};

// 能放进 Context 槽位或算子端口的全部类型。
using Value =
    std::variant<std::monostate, bool, std::int64_t, double, std::string, Image, Region, Pose2D,
                 std::vector<Pose2D>, std::vector<Detection>, std::vector<Measurement>,
                 AnomalyResult, std::vector<Line2D>, std::vector<Circle2D>>;

}  // namespace oi
