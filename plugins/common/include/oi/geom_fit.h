// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 稳健拟合直线和圆，给找线、找圆这类算子用（插件共用代码，不是插件）。只用标准 C++，不依赖 OpenCV。
// CMake 目标 oi::geom_fit（静态库）。
//
// 稳健拟合分两步：
//   1.
//   初值用最小中值法（LMedS）：直线取两点、圆取三点作为候选，选“所有点残差平方的中值”最小的候选。
//      组合数不超过 kMaxCandidates 时全部遍历，超过时用固定种子的伪随机序列抽取 kMaxCandidates 组。
//      同样的输入在同一平台上结果逐位相同。离群点不到一半时都能找对。
//   2. 精修：残差绝对值不超过门限的点为内点，用内点做最小二乘（直线：正交最小二乘；圆：几何距离
//      最小二乘），再按新结果重选内点，直到内点不再变化或达到最大轮数。
// 坐标单位不限（像素或毫米），门限、残差和均方根都与坐标同单位。
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "oi/types.h"

namespace oi {
namespace geom {

// 最小中值法最多试多少组候选。
constexpr std::size_t kMaxCandidates = 300;

// 直线：经过 point，方向为单位向量 direction。direction 的正负由拟合过程决定，调用方按需要翻转。
struct Line {
    Point2D point;
    Point2D direction{1.0, 0.0};
};

struct Circle {
    Point2D center;
    double radius = 0.0;
};

// 点到直线、圆周的距离（非负）。
double distanceToLine(const Line& line, const Point2D& p);
double distanceToCircle(const Circle& circle, const Point2D& p);

// 最小二乘拟合，全部点都参与。
// - fitLine：正交最小二乘（点到直线的垂直距离平方和最小）。point 是这些点的重心。
// - fitCircle：几何距离最小二乘（Σ(‖p − c‖ − r)² 最小）。initial 为 nullptr 时用 Taubin 代数拟合
//   作初值，否则从 initial 开始做 Levenberg–Marquardt 迭代。
// rms 输出残差的均方根，可以为 nullptr。点数不够（直线少于 2 个、圆少于 3 个）、点全重合、
// 圆的点全在一条直线上或迭代不收敛时返回 false，*out 和 *rms 不变。
bool fitLine(const Point2D* points, std::size_t count, Line* out, double* rms);
bool fitCircle(const Point2D* points, std::size_t count, const Circle* initial, Circle* out,
               double* rms);

struct RobustOptions {
    double outlier_threshold = 1.0;  // 残差绝对值不超过它的点为内点，必须为正
    std::size_t min_inliers = 0;  // 内点少于它就算没找到；小于 2（直线）或 3（圆）时按 2 或 3 算
    int max_rounds = 10;  // 精修的最大轮数，至少 1
};

struct RobustStats {
    std::size_t num_inliers = 0;
    double rms = 0.0;  // 内点残差的均方根
};

// 稳健拟合器。缓冲区放在对象里复用：先 reserve 最大点数，之后点数不超过它时 fit 不再分配内存。
// 不是线程安全的，每个线程用自己的对象。
//
// fit 找到时返回 true，写 *out 和 *stats（可以为 nullptr）。inlier_mask 可以为 nullptr；
// 不为空时长度至少 count，输出每个点是不是内点（1 或 0），没找到时全为 0。
// 没找到（点数不够、输入退化、内点少于 min_inliers）或参数不对时返回 false，*out 和 *stats 不变。
// 达到最大轮数仍未收敛时，输出的是用最后一组内点拟合的结果，这组内点里可能有个别点略超门限。
class RobustLineFitter {
public:
    void reserve(std::size_t max_points);
    bool fit(const Point2D* points, std::size_t count, const RobustOptions& options, Line* out,
             std::uint8_t* inlier_mask, RobustStats* stats);

private:
    std::vector<double> scratch_;
    std::vector<Point2D> inliers_;
    std::vector<std::uint8_t> mask_;
    std::vector<std::uint8_t> next_mask_;
};

class RobustCircleFitter {
public:
    void reserve(std::size_t max_points);
    bool fit(const Point2D* points, std::size_t count, const RobustOptions& options, Circle* out,
             std::uint8_t* inlier_mask, RobustStats* stats);

private:
    std::vector<double> scratch_;
    std::vector<Point2D> inliers_;
    std::vector<std::uint8_t> mask_;
    std::vector<std::uint8_t> next_mask_;
};

}  // namespace geom
}  // namespace oi
