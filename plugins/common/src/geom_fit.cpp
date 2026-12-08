// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

#include "oi/geom_fit.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace oi {
namespace geom {
namespace {

// SplitMix64：固定种子的伪随机序列，只用整数运算，各平台给出同样的序列。
class SplitMix64 {
public:
    explicit SplitMix64(std::uint64_t seed) : state_(seed) {}

    std::uint64_t next() {
        state_ += 0x9E3779B97F4A7C15ULL;
        std::uint64_t z = state_;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }

    // [0, n) 里的整数，n > 0。
    std::size_t below(std::size_t n) { return static_cast<std::size_t>(next() % n); }

private:
    std::uint64_t state_;
};

constexpr std::uint64_t kSeed = 0x4F70656E496E7370ULL;  // "OpenInsp"

// 点数相对散布多小时认为点全在一条直线上：垂直方向的均方根 < kCollinearRatio × 沿线方向的均方根。
constexpr double kCollinearRatio = 1e-10;

// C(n, k)（k 为 2 或 3），超过 limit 时返回 limit + 1。
std::size_t combinationsCapped(std::size_t n, std::size_t k, std::size_t limit) {
    if (k > n) return 0;
    std::size_t c = 1;
    for (std::size_t i = 1; i <= k; ++i) {
        c = c * (n - i + 1) / i;  // C(n, i) = C(n, i - 1) × (n − i + 1) / i，每一步都是整数
        if (c > limit) return limit + 1;
    }
    return c;
}

// 3×3 线性方程组，部分选主元的高斯消元。系数矩阵奇异时返回 false。
bool solve3(double m[3][3], double rhs[3], double x[3]) {
    for (int col = 0; col < 3; ++col) {
        int pivot = col;
        for (int row = col + 1; row < 3; ++row) {
            if (std::abs(m[row][col]) > std::abs(m[pivot][col])) pivot = row;
        }
        if (!(std::abs(m[pivot][col]) > 0.0)) return false;
        if (pivot != col) {
            for (int k = 0; k < 3; ++k) std::swap(m[col][k], m[pivot][k]);
            std::swap(rhs[col], rhs[pivot]);
        }
        for (int row = col + 1; row < 3; ++row) {
            const double f = m[row][col] / m[col][col];
            for (int k = col; k < 3; ++k) m[row][k] -= f * m[col][k];
            rhs[row] -= f * rhs[col];
        }
    }
    for (int row = 2; row >= 0; --row) {
        double s = rhs[row];
        for (int k = row + 1; k < 3; ++k) s -= m[row][k] * x[k];
        x[row] = s / m[row][row];
        if (!std::isfinite(x[row])) return false;
    }
    return true;
}

// 点全重合或全在一条直线上（圆拟合的退化情况）。
bool nearlyCollinear(const Point2D* p, std::size_t count) {
    Line line;
    if (!fitLine(p, count, &line, nullptr)) return true;
    double along = 0.0;
    double across = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        const double dx = p[i].x - line.point.x;
        const double dy = p[i].y - line.point.y;
        const double u = dx * line.direction.x + dy * line.direction.y;
        const double v = dx * line.direction.y - dy * line.direction.x;
        along += u * u;
        across += v * v;
    }
    return !(across > kCollinearRatio * kCollinearRatio * along);
}

// Taubin 代数拟合圆（G. Taubin, IEEE PAMI 1991）。在去掉重心的坐标上，用牛顿法从 0 开始求特征多项式
// 最小的正根（做法见 N. Chernov,《Circular and Linear Regression》, 2010），再由它算出圆心和半径。
bool taubinFit(const Point2D* p, std::size_t count, Circle* out) {
    const double n = static_cast<double>(count);
    double mean_x = 0.0;
    double mean_y = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        mean_x += p[i].x;
        mean_y += p[i].y;
    }
    mean_x /= n;
    mean_y /= n;

    double mxx = 0.0, myy = 0.0, mxy = 0.0, mxz = 0.0, myz = 0.0, mzz = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        const double x = p[i].x - mean_x;
        const double y = p[i].y - mean_y;
        const double z = x * x + y * y;
        mxx += x * x;
        myy += y * y;
        mxy += x * y;
        mxz += x * z;
        myz += y * z;
        mzz += z * z;
    }
    mxx /= n;
    myy /= n;
    mxy /= n;
    mxz /= n;
    myz /= n;
    mzz /= n;

    const double mz = mxx + myy;
    const double cov_xy = mxx * myy - mxy * mxy;
    const double var_z = mzz - mz * mz;
    const double a3 = 4.0 * mz;
    const double a2 = -3.0 * mz * mz - mzz;
    const double a1 = var_z * mz + 4.0 * cov_xy * mz - mxz * mxz - myz * myz;
    const double a0 =
        mxz * (mxz * myy - myz * mxy) + myz * (myz * mxx - mxz * mxy) - var_z * cov_xy;

    double eta = 0.0;
    double value = a0;
    for (int iter = 0; iter < 100; ++iter) {
        const double slope = a1 + eta * (2.0 * a2 + 3.0 * a3 * eta);
        const double next = eta - value / slope;
        if (next == eta || !std::isfinite(next)) break;
        const double next_value = a0 + next * (a1 + next * (a2 + next * a3));
        if (std::abs(next_value) >= std::abs(value)) break;
        eta = next;
        value = next_value;
    }

    const double det = eta * eta - eta * mz + cov_xy;
    if (!(std::abs(det) > 0.0)) return false;
    const double cx = (mxz * (myy - eta) - myz * mxy) / det / 2.0;
    const double cy = (myz * (mxx - eta) - mxz * mxy) / det / 2.0;
    const double r = std::sqrt(cx * cx + cy * cy + mz);
    if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(r)) return false;
    out->center = {cx + mean_x, cy + mean_y};
    out->radius = r;
    return true;
}

double circleCost(const Point2D* p, std::size_t count, double a, double b, double r) {
    double s = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        const double dx = p[i].x - a;
        const double dy = p[i].y - b;
        const double e = std::sqrt(dx * dx + dy * dy) - r;
        s += e * e;
    }
    return s;
}

// 几何距离最小二乘：Levenberg–Marquardt，参数 (a, b, r)，残差 e_i = ‖p_i − (a, b)‖ − r。
bool refineCircle(const Point2D* p, std::size_t count, Circle* c, double* cost_out) {
    double a = c->center.x;
    double b = c->center.y;
    double r = c->radius;
    double cost = circleCost(p, count, a, b, r);
    if (!std::isfinite(cost) || !(r > 0.0)) return false;

    double lambda = 1e-3;
    for (int iter = 0; iter < 100; ++iter) {
        // 法方程 JᵀJ·δ = −Jᵀe，第 i 行 J_i = (−u_x, −u_y, −1)，u 为圆心指向点的单位向量。
        double n00 = 0.0, n01 = 0.0, n02 = 0.0, n11 = 0.0, n12 = 0.0, n22 = 0.0;
        double g0 = 0.0, g1 = 0.0, g2 = 0.0;
        for (std::size_t i = 0; i < count; ++i) {
            const double dx = p[i].x - a;
            const double dy = p[i].y - b;
            const double d = std::sqrt(dx * dx + dy * dy);
            const double ux = d > 0.0 ? dx / d : 0.0;
            const double uy = d > 0.0 ? dy / d : 0.0;
            const double e = d - r;
            n00 += ux * ux;
            n01 += ux * uy;
            n02 += ux;
            n11 += uy * uy;
            n12 += uy;
            n22 += 1.0;
            g0 -= ux * e;
            g1 -= uy * e;
            g2 -= e;
        }

        bool accepted = false;
        double step[3] = {0.0, 0.0, 0.0};
        while (lambda <= 1e12) {
            double m[3][3] = {{n00 * (1.0 + lambda), n01, n02},
                              {n01, n11 * (1.0 + lambda), n12},
                              {n02, n12, n22 * (1.0 + lambda)}};
            double rhs[3] = {-g0, -g1, -g2};
            if (solve3(m, rhs, step)) {
                const double na = a + step[0];
                const double nb = b + step[1];
                const double nr = r + step[2];
                if (nr > 0.0) {
                    const double next_cost = circleCost(p, count, na, nb, nr);
                    if (next_cost < cost) {
                        a = na;
                        b = nb;
                        r = nr;
                        cost = next_cost;
                        accepted = true;
                        break;
                    }
                }
            }
            lambda *= 10.0;
        }
        if (!accepted) break;  // 已经降不下去了
        lambda = std::max(lambda * 0.1, 1e-12);
        const double scale = 1.0 + std::abs(a) + std::abs(b) + r;
        if (std::abs(step[0]) + std::abs(step[1]) + std::abs(step[2]) <= 1e-13 * scale) break;
    }

    if (!std::isfinite(a) || !std::isfinite(b) || !std::isfinite(r) || !(r > 0.0)) return false;
    c->center = {a, b};
    c->radius = r;
    if (cost_out != nullptr) *cost_out = cost;
    return true;
}

struct LineOps {
    using Model = Line;
    static constexpr std::size_t kMinimal = 2;

    static bool fromMinimal(const Point2D* p, const std::size_t* idx, Model* m) {
        const Point2D& a = p[idx[0]];
        const Point2D& b = p[idx[1]];
        const double dx = b.x - a.x;
        const double dy = b.y - a.y;
        const double len = std::sqrt(dx * dx + dy * dy);
        if (!(len > 0.0) || !std::isfinite(len)) return false;
        m->point = a;
        m->direction = {dx / len, dy / len};
        return true;
    }

    static double distance(const Model& m, const Point2D& p) { return distanceToLine(m, p); }

    static bool refit(const Point2D* p, std::size_t count, const Model& /*current*/, Model* out) {
        return fitLine(p, count, out, nullptr);
    }
};

struct CircleOps {
    using Model = Circle;
    static constexpr std::size_t kMinimal = 3;

    // 三点的外接圆。三点共线或有重合点时没有。
    static bool fromMinimal(const Point2D* p, const std::size_t* idx, Model* m) {
        const Point2D& a = p[idx[0]];
        const double bx = p[idx[1]].x - a.x;
        const double by = p[idx[1]].y - a.y;
        const double cx = p[idx[2]].x - a.x;
        const double cy = p[idx[2]].y - a.y;
        const double cross = bx * cy - by * cx;
        const double b2 = bx * bx + by * by;
        const double c2 = cx * cx + cy * cy;
        if (!(std::abs(cross) > 1e-12 * std::sqrt(b2 * c2))) return false;
        const double ux = (cy * b2 - by * c2) / (2.0 * cross);
        const double uy = (bx * c2 - cx * b2) / (2.0 * cross);
        const double r = std::sqrt(ux * ux + uy * uy);
        if (!std::isfinite(r)) return false;
        m->center = {a.x + ux, a.y + uy};
        m->radius = r;
        return true;
    }

    static double distance(const Model& m, const Point2D& p) { return distanceToCircle(m, p); }

    static bool refit(const Point2D* p, std::size_t count, const Model& current, Model* out) {
        return fitCircle(p, count, &current, out, nullptr);
    }
};

template <class Ops>
std::size_t selectInliers(const typename Ops::Model& model, const Point2D* points,
                          std::size_t count, double threshold, std::uint8_t* mask) {
    std::size_t num = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const bool in = Ops::distance(model, points[i]) <= threshold;
        mask[i] = static_cast<std::uint8_t>(in ? 1 : 0);
        if (in) ++num;
    }
    return num;
}

template <class Ops>
bool robustFit(const Point2D* points, std::size_t count, const RobustOptions& options,
               std::vector<double>& scratch, std::vector<Point2D>& inliers,
               std::vector<std::uint8_t>& mask, std::vector<std::uint8_t>& next_mask,
               typename Ops::Model* out, std::uint8_t* inlier_mask, RobustStats* stats) {
    using Model = typename Ops::Model;
    if (inlier_mask != nullptr) std::fill(inlier_mask, inlier_mask + count, std::uint8_t{0});
    if (points == nullptr || out == nullptr) return false;
    const double threshold = options.outlier_threshold;
    if (!(threshold > 0.0) || !std::isfinite(threshold) || options.max_rounds < 1) return false;
    const std::size_t min_inliers = std::max(options.min_inliers, Ops::kMinimal);
    if (count < min_inliers) return false;

    if (scratch.size() < count) scratch.resize(count);
    if (inliers.size() < count) inliers.resize(count);
    if (mask.size() < count) mask.resize(count);
    if (next_mask.size() < count) next_mask.resize(count);

    // 1. 最小中值法求初值。
    const std::size_t mid = (count - 1) / 2;
    double best_median = std::numeric_limits<double>::infinity();
    Model best;
    bool have_best = false;
    auto evaluate = [&](const std::size_t* idx) {
        Model m;
        if (!Ops::fromMinimal(points, idx, &m)) return;
        for (std::size_t i = 0; i < count; ++i) {
            const double d = Ops::distance(m, points[i]);
            scratch[i] = d * d;
        }
        const auto first = scratch.begin();
        std::nth_element(first, first + static_cast<std::ptrdiff_t>(mid),
                         first + static_cast<std::ptrdiff_t>(count));
        const double median = scratch[mid];
        if (median < best_median) {
            best_median = median;
            best = m;
            have_best = true;
        }
    };

    std::size_t idx[3] = {0, 0, 0};
    if (combinationsCapped(count, Ops::kMinimal, kMaxCandidates) <= kMaxCandidates) {
        for (idx[0] = 0; idx[0] < count; ++idx[0]) {
            for (idx[1] = idx[0] + 1; idx[1] < count; ++idx[1]) {
                if constexpr (Ops::kMinimal == 2) {
                    evaluate(idx);
                } else {
                    for (idx[2] = idx[1] + 1; idx[2] < count; ++idx[2]) evaluate(idx);
                }
            }
        }
    } else {
        SplitMix64 rng(kSeed);
        for (std::size_t t = 0; t < kMaxCandidates; ++t) {
            // 不重复地抽 kMinimal 个下标：后抽的跳过已经抽到的。
            idx[0] = rng.below(count);
            idx[1] = rng.below(count - 1);
            if (idx[1] >= idx[0]) ++idx[1];
            if constexpr (Ops::kMinimal == 3) {
                const std::size_t lo = std::min(idx[0], idx[1]);
                const std::size_t hi = std::max(idx[0], idx[1]);
                idx[2] = rng.below(count - 2);
                if (idx[2] >= lo) ++idx[2];
                if (idx[2] >= hi) ++idx[2];
            }
            evaluate(idx);
        }
    }
    if (!have_best) return false;

    // 2. 用内点精修，直到内点不再变化。
    Model model = best;
    std::size_t num = selectInliers<Ops>(model, points, count, threshold, mask.data());
    for (int round = 0; round < options.max_rounds; ++round) {
        if (num < min_inliers) return false;
        std::size_t k = 0;
        for (std::size_t i = 0; i < count; ++i) {
            if (mask[i] != 0) inliers[k++] = points[i];
        }
        Model next;
        if (!Ops::refit(inliers.data(), num, model, &next)) return false;
        model = next;
        const std::size_t next_num =
            selectInliers<Ops>(model, points, count, threshold, next_mask.data());
        if (next_num == num &&
            std::equal(mask.begin(), mask.begin() + static_cast<std::ptrdiff_t>(count),
                       next_mask.begin())) {
            break;
        }
        if (round + 1 == options.max_rounds) break;  // 保留“用 mask 这组内点拟合”的结果
        std::swap(mask, next_mask);
        num = next_num;
    }

    double sum_sq = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        if (mask[i] != 0) {
            const double d = Ops::distance(model, points[i]);
            sum_sq += d * d;
        }
    }
    *out = model;
    if (stats != nullptr) {
        stats->num_inliers = num;
        stats->rms = std::sqrt(sum_sq / static_cast<double>(num));
    }
    if (inlier_mask != nullptr)
        std::copy(mask.begin(), mask.begin() + static_cast<std::ptrdiff_t>(count), inlier_mask);
    return true;
}

}  // namespace

double distanceToLine(const Line& line, const Point2D& p) {
    const double dx = p.x - line.point.x;
    const double dy = p.y - line.point.y;
    return std::abs(dx * line.direction.y - dy * line.direction.x);
}

double distanceToCircle(const Circle& circle, const Point2D& p) {
    const double dx = p.x - circle.center.x;
    const double dy = p.y - circle.center.y;
    return std::abs(std::sqrt(dx * dx + dy * dy) - circle.radius);
}

bool fitLine(const Point2D* points, std::size_t count, Line* out, double* rms) {
    if (points == nullptr || out == nullptr || count < 2) return false;
    const double n = static_cast<double>(count);
    double mean_x = 0.0;
    double mean_y = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        mean_x += points[i].x;
        mean_y += points[i].y;
    }
    mean_x /= n;
    mean_y /= n;

    double sxx = 0.0, sxy = 0.0, syy = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        const double dx = points[i].x - mean_x;
        const double dy = points[i].y - mean_y;
        sxx += dx * dx;
        sxy += dx * dy;
        syy += dy * dy;
    }
    if (!(sxx + syy > 0.0) || !std::isfinite(sxx + syy + sxy)) return false;

    // 散布矩阵最大特征值对应的特征向量就是直线方向。
    const double theta = 0.5 * std::atan2(2.0 * sxy, sxx - syy);
    Line line;
    line.point = {mean_x, mean_y};
    line.direction = {std::cos(theta), std::sin(theta)};
    if (rms != nullptr) {
        double sum_sq = 0.0;
        for (std::size_t i = 0; i < count; ++i) {
            const double d = distanceToLine(line, points[i]);
            sum_sq += d * d;
        }
        *rms = std::sqrt(sum_sq / n);
    }
    *out = line;
    return true;
}

bool fitCircle(const Point2D* points, std::size_t count, const Circle* initial, Circle* out,
               double* rms) {
    if (points == nullptr || out == nullptr || count < 3) return false;
    if (nearlyCollinear(points, count)) return false;
    Circle c;
    if (initial != nullptr) {
        c = *initial;
    } else if (!taubinFit(points, count, &c)) {
        return false;
    }
    double cost = 0.0;
    if (!refineCircle(points, count, &c, &cost)) return false;
    *out = c;
    if (rms != nullptr) *rms = std::sqrt(cost / static_cast<double>(count));
    return true;
}

void RobustLineFitter::reserve(std::size_t max_points) {
    scratch_.resize(max_points);
    inliers_.resize(max_points);
    mask_.resize(max_points);
    next_mask_.resize(max_points);
}

bool RobustLineFitter::fit(const Point2D* points, std::size_t count, const RobustOptions& options,
                           Line* out, std::uint8_t* inlier_mask, RobustStats* stats) {
    return robustFit<LineOps>(points, count, options, scratch_, inliers_, mask_, next_mask_, out,
                              inlier_mask, stats);
}

void RobustCircleFitter::reserve(std::size_t max_points) {
    scratch_.resize(max_points);
    inliers_.resize(max_points);
    mask_.resize(max_points);
    next_mask_.resize(max_points);
}

bool RobustCircleFitter::fit(const Point2D* points, std::size_t count, const RobustOptions& options,
                             Circle* out, std::uint8_t* inlier_mask, RobustStats* stats) {
    return robustFit<CircleOps>(points, count, options, scratch_, inliers_, mask_, next_mask_, out,
                                inlier_mask, stats);
}

}  // namespace geom
}  // namespace oi
