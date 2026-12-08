// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一维亚像素卡尺边缘提取核心（插件共用代码，不是插件），给 measure.caliper 和找线/找圆算子复用。
// CMake 目标 oi::edge_core（静态库，依赖 oi::cv_bridge 与 opencv_imgproc）。
//
// 流程：
//   1. 采样：支持矩形（cv::warpAffine）和圆弧（cv::remap）两种双线性采样。
//   2. 沿投影宽度求平均得到一维灰度剖面。
//   3. 一维高斯平滑（±3σ，边界钳位）。
//   4. 中心差分求梯度、找局部极值并做三点抛物线亚像素插值。
//   5. 按极性和选择策略（first / last / strongest）选单边或相反极性边对。
//
// 缓冲区放在 EdgeExtractor 对象内复用：在 init() 中调用 configure() 和 reserve() 后，
// 只要单把卡尺尺寸不超过预分配上限，热路径不再分配内存。实例不是线程安全的。
#pragma once

#include <cstddef>
#include <cstdint>
#include <opencv2/core.hpp>
#include <vector>

#include "oi/types.h"

namespace oi {
namespace edge {

// 单把卡尺采样区域总像素上限（4096²）：防止长宽同时取大值时预分配几十 GB 内存；
// 按上限预分配（U16 2 字节 + 圆弧两张 float 映射表 8 字节）最多占用约 168 MB。
constexpr std::size_t kMaxSamplePixels = 16777216;

enum class Polarity { kAny, kDarkToLight, kLightToDark };
enum class Select { kFirst, kLast, kStrongest };

struct EdgeCandidate {
    double pos = 0.0;   // 相对卡尺中心、沿搜索方向的有符号亚像素距离（像素）
    double grad = 0.0;  // 抛物线顶点处的有符号梯度（灰度/像素）
};

struct EdgePair {
    EdgeCandidate first;
    EdgeCandidate second;
};

// 矩形卡尺采样规格：搜索方向 d = (cos θ, -sin θ)，法向 n = (sin θ, cos θ)，逆时针为正。
struct RectSpec {
    double center_x = 0.0;
    double center_y = 0.0;
    double angle_deg = 0.0;
    double length = 100.0;  // 沿搜索方向的长度（像素）
    double width = 10.0;    // 垂直搜索方向的投影宽度（像素）
};

// 圆弧卡尺采样规格：沿圆弧在同一半径上求平均，消除矩形卡尺在圆周上的曲率收缩偏差。
// 第 v 行第 u 列对应图像点 C + r_u · (cos(φ + t_v/R), -sin(φ + t_v/R))，
// 其中 t_v = v - (W - 1)/2，outward 时 r_u = R + s_u，inward 时 r_u = R - s_u。
struct ArcSpec {
    double center_x = 0.0;   // 圆心 x（像素）
    double center_y = 0.0;   // 圆心 y（像素）
    double radius = 50.0;    // 期望半径 R（像素，须 > 0）
    double angle_deg = 0.0;  // 卡尺中心所在方位角 φ（度，图像上逆时针为正）
    double length = 30.0;    // 沿径向的搜索长度（像素）
    double width = 10.0;     // 沿圆弧的投影宽度 W（像素）
    bool outward = true;     // true 沿半径向外搜，false 沿半径向内搜
};

class EdgeExtractor {
public:
    EdgeExtractor();

    // 配置平滑 σ（[0.3, 20]）与最小梯度门限 min_contrast（[1, 65535]），预计算一维高斯核。
    // 参数不合法时返回 false，对象保持原配置不变。
    bool configure(double sigma, double min_contrast);

    // 预分配热路径缓冲区（含可选的圆弧采样映射表），避免每帧内存分配。
    // 预留像素数不超过 kMaxSamplePixels，超过时按上限截断。
    void reserve(int max_length, int max_width, bool reserve_arc_maps = false);

    // 矩形采样并提取全部候选边缘；src 须为单通道 U8 或 U16。
    // 尺寸不合法、长×宽超过 kMaxSamplePixels 或任一采样角点越界时清空候选并返回 false。
    bool extractRect(const cv::Mat& src, const RectSpec& spec);
    bool extractRect(const Image& image, const RectSpec& spec);

    // 圆弧采样并提取全部候选边缘；src 须为单通道 U8 或 U16。
    // 尺寸/半径不合法、长×宽超过 kMaxSamplePixels、搜索线段穿过圆心（min(r_start, r_end) < 0，
    // 即 radius < (round(length) - 1) / 2）或任一采样点越界时清空候选并返回 false。
    bool extractArc(const cv::Mat& src, const ArcSpec& spec);
    bool extractArc(const Image& image, const ArcSpec& spec);

    // 返回最近一次提取得到的全部候选边缘（按沿搜索方向升序排列）。
    const std::vector<EdgeCandidate>& edges() const { return all_edges_; }

    // 按极性与策略选出单条边；无满足条件的边时返回 nullptr。
    const EdgeCandidate* selectEdge(Polarity polarity, Select select) const;

    // 按极性与策略配对相反极性边；找到时写 *out 并返回 true，否则返回 false。
    bool selectPair(Polarity polarity, Select select, EdgePair* out) const;

private:
    void buildGaussianKernel();
    cv::Mat acquirePatch(int wid, int len, int cv_type, std::size_t elem_size);
    void runProfileAndDetect(const cv::Mat& patch, int sample_len, int sample_wid, double half_u);
    void computeProfile(const cv::Mat& patch, int len, int wid);
    void smoothProfile(int len);
    void computeGradient(int len);
    void detectAllEdges(int len, double half_u);

    double sigma_ = 1.5;
    double min_contrast_ = 20.0;
    int kernel_radius_ = 5;
    std::vector<double> gaussian_kernel_;

    // 热路径复用的工作缓冲区（按字节/float 底层存储，尺寸变化不超过上限时不重新分配）。
    std::vector<std::uint8_t> patch_storage_;
    std::vector<float> map_x_storage_;
    std::vector<float> map_y_storage_;
    std::vector<double> profile_;
    std::vector<double> smoothed_;
    std::vector<double> gradient_;
    std::vector<EdgeCandidate> all_edges_;
};

}  // namespace edge
}  // namespace oi
