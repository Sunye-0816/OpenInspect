// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一维亚像素卡尺边缘提取核心（oi::edge_core）。

#include "oi/edge_core.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <opencv2/imgproc.hpp>

#include "oi/cv_bridge.h"

namespace oi {
namespace edge {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kBoundsEps = 1e-9;
constexpr double kMinRadius = 1e-6;

bool isValidSource(const cv::Mat& src) {
    return !src.empty() && src.channels() == 1 && (src.depth() == CV_8U || src.depth() == CV_16U);
}

bool roundSampleDims(double length, double width, int* out_len, int* out_wid) {
    if (!std::isfinite(length) || !std::isfinite(width)) return false;
    const long long len_ll = std::llround(length);
    const long long wid_ll = std::llround(width);
    if (len_ll < 3 || wid_ll < 1 || len_ll > 100000 || wid_ll > 100000) return false;
    const std::uint64_t pixels =
        static_cast<std::uint64_t>(len_ll) * static_cast<std::uint64_t>(wid_ll);
    if (pixels > static_cast<std::uint64_t>(kMaxSamplePixels)) return false;
    *out_len = static_cast<int>(len_ll);
    *out_wid = static_cast<int>(wid_ll);
    return true;
}

bool cornersInsideImage(double cx, double cy, double dx, double dy, double nx, double ny,
                        double half_u, double half_v, int img_w, int img_h) {
    const double max_x = static_cast<double>(img_w - 1) + kBoundsEps;
    const double max_y = static_cast<double>(img_h - 1) + kBoundsEps;
    for (double su : {-1.0, 1.0}) {
        for (double sv : {-1.0, 1.0}) {
            const double px = cx + su * half_u * dx + sv * half_v * nx;
            const double py = cy + su * half_u * dy + sv * half_v * ny;
            if (px < -kBoundsEps || px > max_x || py < -kBoundsEps || py > max_y) {
                return false;
            }
        }
    }
    return true;
}

}  // namespace

EdgeExtractor::EdgeExtractor() { buildGaussianKernel(); }

bool EdgeExtractor::configure(double sigma, double min_contrast) {
    if (!std::isfinite(sigma) || sigma < 0.3 || sigma > 20.0) return false;
    if (!std::isfinite(min_contrast) || min_contrast < 1.0 || min_contrast > 65535.0) return false;
    sigma_ = sigma;
    min_contrast_ = min_contrast;
    buildGaussianKernel();
    return true;
}

void EdgeExtractor::reserve(int max_length, int max_width, bool reserve_arc_maps) {
    const std::size_t len = static_cast<std::size_t>(std::max(max_length, 3));
    const std::size_t wid = static_cast<std::size_t>(std::max(max_width, 1));
    const std::size_t pixels = (len > kMaxSamplePixels / wid) ? kMaxSamplePixels : (len * wid);
    // 按 U16（2 字节/像素）预留底层缓冲，U8 和 U16 都能零分配复用。
    if (patch_storage_.size() < pixels * 2) {
        patch_storage_.resize(pixels * 2);
    }
    if (reserve_arc_maps) {
        if (map_x_storage_.size() < pixels) map_x_storage_.resize(pixels);
        if (map_y_storage_.size() < pixels) map_y_storage_.resize(pixels);
    }
    const std::size_t prof_len = std::min(len, kMaxSamplePixels);
    profile_.reserve(prof_len);
    smoothed_.reserve(prof_len);
    gradient_.reserve(prof_len);
    all_edges_.reserve(64);
}

bool EdgeExtractor::extractRect(const cv::Mat& src, const RectSpec& spec) {
    all_edges_.clear();
    if (!isValidSource(src)) return false;
    if (!std::isfinite(spec.center_x) || !std::isfinite(spec.center_y) ||
        !std::isfinite(spec.angle_deg)) {
        return false;
    }
    int sample_len = 0;
    int sample_wid = 0;
    if (!roundSampleDims(spec.length, spec.width, &sample_len, &sample_wid)) return false;

    // 搜索方向 d = (cos θ, -sin θ)，法向 n = (sin θ, cos θ)，逆时针为正。
    const double rad = spec.angle_deg * kPi / 180.0;
    const double dx = std::cos(rad);
    const double dy = -std::sin(rad);
    const double nx = std::sin(rad);
    const double ny = std::cos(rad);

    const double half_u = 0.5 * static_cast<double>(sample_len - 1);
    const double half_v = 0.5 * static_cast<double>(sample_wid - 1);

    if (!cornersInsideImage(spec.center_x, spec.center_y, dx, dy, nx, ny, half_u, half_v, src.cols,
                            src.rows)) {
        return false;
    }

    // 小图像素 (u, v) -> 图像坐标 中心 + (u - half_u) * d + (v - half_v) * n。
    double m_data[6] = {
        dx, nx, spec.center_x - half_u * dx - half_v * nx,
        dy, ny, spec.center_y - half_u * dy - half_v * ny,
    };
    const cv::Mat inv_map(2, 3, CV_64F, m_data);
    cv::Mat patch = acquirePatch(sample_wid, sample_len, src.type(), src.elemSize());
    cv::warpAffine(src, patch, inv_map, cv::Size(sample_len, sample_wid),
                   cv::INTER_LINEAR | cv::WARP_INVERSE_MAP, cv::BORDER_REPLICATE);

    runProfileAndDetect(patch, sample_len, sample_wid, half_u);
    return true;
}

bool EdgeExtractor::extractRect(const Image& image, const RectSpec& spec) {
    all_edges_.clear();
    if (image.empty()) return false;
    return extractRect(toMat(image), spec);
}

bool EdgeExtractor::extractArc(const cv::Mat& src, const ArcSpec& spec) {
    all_edges_.clear();
    if (!isValidSource(src)) return false;
    if (!std::isfinite(spec.center_x) || !std::isfinite(spec.center_y) ||
        !std::isfinite(spec.radius) || !std::isfinite(spec.angle_deg) || spec.radius < kMinRadius) {
        return false;
    }
    int sample_len = 0;
    int sample_wid = 0;
    if (!roundSampleDims(spec.length, spec.width, &sample_len, &sample_wid)) return false;

    const double half_u = 0.5 * static_cast<double>(sample_len - 1);
    const double half_v = 0.5 * static_cast<double>(sample_wid - 1);
    const double phi = spec.angle_deg * kPi / 180.0;
    const double inv_r = 1.0 / spec.radius;
    const double dir = spec.outward ? 1.0 : -1.0;
    const double r_start = spec.radius - dir * half_u;
    const double r_end = spec.radius + dir * half_u;
    // 搜索线段不允许穿过圆心（负半径会采到圆心另一侧并检出对面假边）。
    if (std::min(r_start, r_end) < 0.0) return false;

    const double max_x = static_cast<double>(src.cols - 1) + kBoundsEps;
    const double max_y = static_cast<double>(src.rows - 1) + kBoundsEps;

    const std::size_t pixels =
        static_cast<std::size_t>(sample_wid) * static_cast<std::size_t>(sample_len);
    if (map_x_storage_.size() < pixels) map_x_storage_.resize(pixels);
    if (map_y_storage_.size() < pixels) map_y_storage_.resize(pixels);

    for (int v = 0; v < sample_wid; ++v) {
        const double t_v = static_cast<double>(v) - half_v;
        const double ang = phi + t_v * inv_r;
        const double cos_a = std::cos(ang);
        const double sin_a = std::sin(ang);

        // 每一行对应固定方位角的一段径向线段，两端点都在图像内则整行都在图像内。
        const double x0 = spec.center_x + r_start * cos_a;
        const double y0 = spec.center_y - r_start * sin_a;
        const double x1 = spec.center_x + r_end * cos_a;
        const double y1 = spec.center_y - r_end * sin_a;
        if (x0 < -kBoundsEps || x0 > max_x || y0 < -kBoundsEps || y0 > max_y || x1 < -kBoundsEps ||
            x1 > max_x || y1 < -kBoundsEps || y1 > max_y) {
            return false;
        }

        const std::size_t row_off =
            static_cast<std::size_t>(v) * static_cast<std::size_t>(sample_len);
        float* const mx_row = map_x_storage_.data() + row_off;
        float* const my_row = map_y_storage_.data() + row_off;
        for (int u = 0; u < sample_len; ++u) {
            const double r_u = r_start + dir * static_cast<double>(u);
            mx_row[u] = static_cast<float>(spec.center_x + r_u * cos_a);
            my_row[u] = static_cast<float>(spec.center_y - r_u * sin_a);
        }
    }

    const cv::Mat map_x(sample_wid, sample_len, CV_32FC1, map_x_storage_.data());
    const cv::Mat map_y(sample_wid, sample_len, CV_32FC1, map_y_storage_.data());
    cv::Mat patch = acquirePatch(sample_wid, sample_len, src.type(), src.elemSize());
    cv::remap(src, patch, map_x, map_y, cv::INTER_LINEAR, cv::BORDER_REPLICATE);

    runProfileAndDetect(patch, sample_len, sample_wid, half_u);
    return true;
}

bool EdgeExtractor::extractArc(const Image& image, const ArcSpec& spec) {
    all_edges_.clear();
    if (image.empty()) return false;
    return extractArc(toMat(image), spec);
}

const EdgeCandidate* EdgeExtractor::selectEdge(Polarity polarity, Select select) const {
    const EdgeCandidate* chosen = nullptr;
    double best_mag = -1.0;
    for (const EdgeCandidate& e : all_edges_) {
        if (polarity == Polarity::kDarkToLight && e.grad <= 0.0) continue;
        if (polarity == Polarity::kLightToDark && e.grad >= 0.0) continue;
        if (select == Select::kFirst) {
            return &e;
        }
        if (select == Select::kLast) {
            chosen = &e;
        } else {
            const double mag = std::abs(e.grad);
            if (chosen == nullptr || mag > best_mag) {
                best_mag = mag;
                chosen = &e;
            }
        }
    }
    return chosen;
}

bool EdgeExtractor::selectPair(Polarity polarity, Select select, EdgePair* out) const {
    bool found = false;
    EdgePair chosen;
    double best_sum = -1.0;

    std::size_t i = 0;
    while (i < all_edges_.size()) {
        const EdgeCandidate& first = all_edges_[i];
        const bool first_pos = first.grad > 0.0;
        if ((polarity == Polarity::kDarkToLight && !first_pos) ||
            (polarity == Polarity::kLightToDark && first_pos)) {
            ++i;
            continue;
        }
        // 向后找第一条与起始边极性相反的边组成一对，配好后从后一条边之后继续找。
        std::size_t j = i + 1;
        while (j < all_edges_.size() && ((all_edges_[j].grad > 0.0) == first_pos)) {
            ++j;
        }
        if (j >= all_edges_.size()) {
            break;
        }
        const EdgePair pair{first, all_edges_[j]};
        if (select == Select::kFirst) {
            if (out != nullptr) *out = pair;
            return true;
        }
        if (select == Select::kLast) {
            chosen = pair;
            found = true;
        } else {
            const double sum = std::abs(pair.first.grad) + std::abs(pair.second.grad);
            if (!found || sum > best_sum) {
                best_sum = sum;
                chosen = pair;
                found = true;
            }
        }
        i = j + 1;
    }

    if (found && out != nullptr) *out = chosen;
    return found;
}

void EdgeExtractor::buildGaussianKernel() {
    kernel_radius_ = std::max(1, static_cast<int>(std::ceil(3.0 * sigma_)));
    const int ksize = 2 * kernel_radius_ + 1;
    gaussian_kernel_.resize(static_cast<std::size_t>(ksize));
    double sum = 0.0;
    const double inv_two_sigma2 = 0.5 / (sigma_ * sigma_);
    for (int i = -kernel_radius_; i <= kernel_radius_; ++i) {
        const double w = std::exp(-static_cast<double>(i * i) * inv_two_sigma2);
        gaussian_kernel_[static_cast<std::size_t>(i + kernel_radius_)] = w;
        sum += w;
    }
    for (double& w : gaussian_kernel_) {
        w /= sum;
    }
}

cv::Mat EdgeExtractor::acquirePatch(int wid, int len, int cv_type, std::size_t elem_size) {
    const std::size_t bytes =
        static_cast<std::size_t>(wid) * static_cast<std::size_t>(len) * elem_size;
    if (patch_storage_.size() < bytes) {
        patch_storage_.resize(bytes);
    }
    return cv::Mat(wid, len, cv_type, patch_storage_.data());
}

void EdgeExtractor::runProfileAndDetect(const cv::Mat& patch, int sample_len, int sample_wid,
                                        double half_u) {
    computeProfile(patch, sample_len, sample_wid);
    smoothProfile(sample_len);
    computeGradient(sample_len);
    detectAllEdges(sample_len, half_u);
}

void EdgeExtractor::computeProfile(const cv::Mat& patch, int len, int wid) {
    profile_.assign(static_cast<std::size_t>(len), 0.0);
    double* const prof = profile_.data();
    if (patch.depth() == CV_8U) {
        for (int v = 0; v < wid; ++v) {
            const auto* row = patch.ptr<std::uint8_t>(v);
            for (int u = 0; u < len; ++u) {
                prof[u] += static_cast<double>(row[u]);
            }
        }
    } else {
        for (int v = 0; v < wid; ++v) {
            const auto* row = patch.ptr<std::uint16_t>(v);
            for (int u = 0; u < len; ++u) {
                prof[u] += static_cast<double>(row[u]);
            }
        }
    }
    const double inv_wid = 1.0 / static_cast<double>(wid);
    for (int u = 0; u < len; ++u) {
        prof[u] *= inv_wid;
    }
}

void EdgeExtractor::smoothProfile(int len) {
    smoothed_.resize(static_cast<std::size_t>(len));
    const int r = kernel_radius_;
    const int last = len - 1;
    const double* const prof = profile_.data();
    const double* const kern = gaussian_kernel_.data();
    double* const sm = smoothed_.data();
    for (int i = 0; i < len; ++i) {
        double acc = 0.0;
        if (i >= r && i + r <= last) {
            const double* p = prof + (i - r);
            for (int k = 0; k <= 2 * r; ++k) {
                acc += kern[k] * p[k];
            }
        } else {
            for (int k = -r; k <= r; ++k) {
                const int idx = std::clamp(i + k, 0, last);
                acc += kern[k + r] * prof[idx];
            }
        }
        sm[i] = acc;
    }
}

void EdgeExtractor::computeGradient(int len) {
    gradient_.assign(static_cast<std::size_t>(len), 0.0);
    const double* const sm = smoothed_.data();
    double* const grad = gradient_.data();
    for (int i = 1; i < len - 1; ++i) {
        grad[i] = 0.5 * (sm[i + 1] - sm[i - 1]);
    }
}

void EdgeExtractor::detectAllEdges(int len, double half_u) {
    all_edges_.clear();
    // 仅在相邻点都具备完整中心差分的内部点上寻峰，避免端点零填充引入假峰；
    // 当卡尺极短（len < 5）时退化到 [1, len - 2]。
    const int i_begin = len >= 5 ? 2 : 1;
    const int i_end = len >= 5 ? len - 2 : len - 1;
    for (int i = i_begin; i < i_end; ++i) {
        const double gm = gradient_[static_cast<std::size_t>(i - 1)];
        const double g0 = gradient_[static_cast<std::size_t>(i)];
        const double gp = gradient_[static_cast<std::size_t>(i + 1)];

        // 非对称不等号处理相邻两点相等的半像素平顶情况，确保同一边缘只触发一次。
        const bool is_pos_peak = (g0 > 0.0 && g0 >= gm && g0 > gp);
        const bool is_neg_peak = (g0 < 0.0 && g0 <= gm && g0 < gp);
        if (!is_pos_peak && !is_neg_peak) {
            continue;
        }

        const double denom = 2.0 * (gm - 2.0 * g0 + gp);
        double delta = 0.0;
        if (std::abs(denom) > 1e-12) {
            delta = std::clamp((gm - gp) / denom, -0.5, 0.5);
        }
        const double peak_grad = g0 - 0.25 * (gm - gp) * delta;
        if (std::abs(peak_grad) < min_contrast_) {
            continue;
        }

        const double sub_idx = static_cast<double>(i) + delta;
        all_edges_.push_back(EdgeCandidate{sub_idx - half_u, peak_grad});
    }
}

}  // namespace edge
}  // namespace oi
