// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 读文字、读码的算子共用：
//   - 找的区域：一个可以斜着放的矩形，它的方向就是内容从左到右的方向；宽或高是 0 时用整张图。
//     带 _fixtured 的算子让它跟着定位的位姿平移、旋转、缩放，换算和 measure.caliper_fixtured 相同。
//   - 把区域转正裁出来，结果的坐标换回原图。
//   - 结果按阅读顺序排，内容用换行连起来。
// 只有头文件，CMake 目标 oi::text_region。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <opencv2/imgproc.hpp>
#include <string>
#include <vector>

#include "oi/op_params.h"
#include "oi/types.h"

namespace oi {

struct TextRegion {
    double center_x = 0.0;  // 像素；跟随定位时是相对位姿参考点的偏移
    double center_y = 0.0;
    double width = 0.0;  // 沿从左到右的方向
    double height = 0.0;
    double angle_deg = 0.0;  // 图像上看逆时针为正，和 Pose2D 相同

    bool wholeImage() const { return width <= 0.0 || height <= 0.0; }
};

constexpr double kMaxTextRegionSide = 100000.0;
// 区域的像素数上限，防止参数写错时占满内存。
constexpr double kMaxTextRegionPixels = 2e8;

inline void addTextRegionParams(bool fixtured, std::vector<ParamDef>* params) {
    params->push_back({"center_x",
                       "Region center X (image px, or offset from the pose when fixtured)", 0.0,
                       0.0, 0.0, "区域中心 X", "px"});
    params->push_back({"center_y",
                       "Region center Y (image px, or offset from the pose when fixtured)", 0.0,
                       0.0, 0.0, "区域中心 Y", "px"});
    params->push_back({"width", "Region size along the reading direction; 0 uses the whole image",
                       0.0, 0.0, kMaxTextRegionSide, "区域宽（0 为整张图）", "px"});
    params->push_back({"height", "Region size across the reading direction; 0 uses the whole image",
                       0.0, 0.0, kMaxTextRegionSide, "区域高（0 为整张图）", "px"});
    params->push_back({"angle_deg", "Reading direction of the region (CCW-positive in image)", 0.0,
                       -360.0, 360.0, "区域方向", "°"});
    if (fixtured) {
        params->push_back({"pose_index",
                           "Index of the pose in the poses input that the region follows",
                           std::int64_t{0}, 0.0, 1000.0, "用第几个位姿（从 0 起）"});
    }
}

inline Status readTextRegion(const Params& params, TextRegion* out) {
    constexpr double kFar = 1e7;
    TextRegion r;
    Status st = readParam(params, "center_x", 0.0, -kFar, kFar, &r.center_x);
    if (st.ok()) st = readParam(params, "center_y", 0.0, -kFar, kFar, &r.center_y);
    if (st.ok()) st = readParam(params, "width", 0.0, 0.0, kMaxTextRegionSide, &r.width);
    if (st.ok()) st = readParam(params, "height", 0.0, 0.0, kMaxTextRegionSide, &r.height);
    if (st.ok()) st = readParam(params, "angle_deg", 0.0, -360.0, 360.0, &r.angle_deg);
    if (st.ok() && r.width * r.height > kMaxTextRegionPixels) {
        st = paramError("width", "times 'height' is too large");
    }
    if (st.ok()) *out = r;
    return st;
}

// 让区域跟着第 index 个位姿走，*out 是图像坐标。没有这个位姿或位姿无效时返回 false。
inline bool followPose(const TextRegion& region, const std::vector<Pose2D>& poses,
                       std::int64_t index, TextRegion* out) {
    if (index < 0 || static_cast<std::size_t>(index) >= poses.size()) return false;
    const Pose2D& pose = poses[static_cast<std::size_t>(index)];
    if (!std::isfinite(pose.x_px) || !std::isfinite(pose.y_px) || !std::isfinite(pose.angle_deg) ||
        !std::isfinite(pose.scale) || pose.scale <= 0.0) {
        return false;
    }
    const double rad = pose.angle_deg * CV_PI / 180.0;
    const double c = std::cos(rad);
    const double s = std::sin(rad);
    out->center_x = pose.x_px + pose.scale * (c * region.center_x + s * region.center_y);
    out->center_y = pose.y_px + pose.scale * (-s * region.center_x + c * region.center_y);
    out->width = region.width * pose.scale;
    out->height = region.height * pose.scale;
    out->angle_deg = region.angle_deg + pose.angle_deg;
    return true;
}

// 图上一个斜着的矩形，和把它转正以后的小图。坐标都是像素中心，y 向下。
// 小图的像素 p 对应原图的 origin + right * p.x + down() * p.y，不缩放。
struct TextFrame {
    cv::Point2d origin;           // 小图左上角像素的中心在原图的位置
    cv::Point2d right{1.0, 0.0};  // 单位向量，从左到右
    cv::Size size;

    cv::Point2d down() const { return {-right.y, right.x}; }
    cv::Point2d toImage(const cv::Point2d& p) const { return origin + right * p.x + down() * p.y; }
    // (-180, 180]。
    double angleDeg() const {
        const double angle = std::atan2(-right.y, right.x) * 180.0 / CV_PI;
        return angle <= -180.0 ? angle + 360.0 : angle + 0.0;  // + 0.0 把 -0 变成 0
    }

    // 裁出转正的小图，超出原图的地方重复边上的像素。
    void crop(const cv::Mat& image, int interpolation, cv::Mat* out) const {
        const cv::Matx23d map(right.x, -right.y, origin.x, right.y, right.x, origin.y);
        cv::warpAffine(image, *out, map, size, interpolation | cv::WARP_INVERSE_MAP,
                       cv::BORDER_REPLICATE);
    }
};

// 区域在 image_size 大的图上的位置。*used 是要用到的那块原图（正着的矩形，四周多留 margin）。
// 区域整个在图外，或者太大（跟随定位放大以后）时返回 false。
inline bool placeTextRegion(const TextRegion& region, const cv::Size& image_size, int margin,
                            TextFrame* frame, cv::Rect* used) {
    const cv::Rect whole(cv::Point(), image_size);
    if (region.wholeImage()) {
        *frame = TextFrame{};
        frame->size = image_size;
        *used = whole;
        return true;
    }
    if (region.width * region.height > kMaxTextRegionPixels) return false;
    const double rad = region.angle_deg * CV_PI / 180.0;
    const cv::Point2d center(region.center_x, region.center_y);
    frame->right = {std::cos(rad), -std::sin(rad)};
    frame->size = {std::max(1, static_cast<int>(std::lround(region.width))),
                   std::max(1, static_cast<int>(std::lround(region.height)))};
    frame->origin = center - frame->right * ((frame->size.width - 1) / 2.0) -
                    frame->down() * ((frame->size.height - 1) / 2.0);

    const double c = std::abs(frame->right.x);
    const double s = std::abs(frame->right.y);
    const cv::Point2d reach((c * frame->size.width + s * frame->size.height) / 2.0,
                            (s * frame->size.width + c * frame->size.height) / 2.0);
    // 先限制到图的范围再取整，中心离得很远时也不会溢出。
    const auto within = [](double v, int limit) {
        return static_cast<int>(std::clamp(v, 0.0, static_cast<double>(limit)));
    };
    const cv::Point first(within(center.x - reach.x, whole.width),
                          within(center.y - reach.y, whole.height));
    const cv::Point last(within(center.x + reach.x + 1.0, whole.width),
                         within(center.y + reach.y + 1.0, whole.height));
    if (last.x <= first.x || last.y <= first.y) return false;
    *used = cv::Rect(first - cv::Point(margin, margin), last + cv::Point(margin, margin)) & whole;
    return true;
}

// 用转正的矩形填 box（kRotatedRect）和 contours（四个角，从内容自己的左上角起顺时针）。
inline void setTextBox(const cv::Point2d& center, const cv::Point2d& right, double width,
                       double height, Detection* out) {
    out->box = Region{};
    out->box.kind = Region::Kind::kRotatedRect;
    out->box.cx = center.x;
    out->box.cy = center.y;
    out->box.width = width;
    out->box.height = height;
    out->box.angle_deg = TextFrame{{}, right, {}}.angleDeg();
    const cv::Point2d w = right * (width / 2.0);
    const cv::Point2d h = cv::Point2d(-right.y, right.x) * (height / 2.0);
    out->contours.assign(1, {});
    for (const cv::Point2d& p : {center - w - h, center + w - h, center + w + h, center - w + h}) {
        out->contours[0].push_back({p.x, p.y});
    }
}

// 按阅读顺序排：从上到下，同一行里从左到右。方向以区域为准（整张图就是 0°）；整块内容倒着或者竖着
// 放时（多数内容的 box.angle_deg 离区域方向 90° 或 180° 更近），按内容自己的方向排。
inline void sortInReadingOrder(double region_angle_deg, std::vector<Detection>* detections) {
    if (detections->size() < 2) return;
    const auto unit = [](double angle_deg) {
        const double rad = angle_deg * CV_PI / 180.0;
        return cv::Point2d(std::cos(rad), -std::sin(rad));
    };
    cv::Point2d sum;
    for (const Detection& d : *detections) sum += unit(d.box.angle_deg) * d.box.width;
    cv::Point2d right = unit(region_angle_deg);
    for (const double turn : {90.0, 180.0, 270.0}) {
        const cv::Point2d other = unit(region_angle_deg + turn);
        if (sum.dot(other) > sum.dot(right) + 1e-6) right = other;
    }
    const cv::Point2d down(-right.y, right.x);
    const auto along = [](const Detection& d, const cv::Point2d& axis) {
        return d.box.cx * axis.x + d.box.cy * axis.y;
    };

    std::stable_sort(
        detections->begin(), detections->end(),
        [&](const Detection& a, const Detection& b) { return along(a, down) < along(b, down); });
    // 中心高低差不到半个字高的算同一行。
    for (auto first = detections->begin(); first != detections->end();) {
        auto last = first + 1;
        while (last != detections->end() &&
               along(*last, down) - along(*first, down) <
                   0.5 * std::min(first->box.height, last->box.height)) {
            ++last;
        }
        std::stable_sort(first, last, [&](const Detection& a, const Detection& b) {
            return along(a, right) < along(b, right);
        });
        first = last;
    }
}

// 每个结果的 text 占一行。
inline std::string joinTexts(const std::vector<Detection>& detections) {
    std::string text;
    for (std::size_t i = 0; i < detections.size(); ++i) {
        if (i > 0) text += '\n';
        text += detections[i].text;
    }
    return text;
}

}  // namespace oi
