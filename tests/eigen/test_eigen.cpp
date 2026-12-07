// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 确认 oi::eigen 能在三个平台上编译链接，并且定义了 EIGEN_MPL2_ONLY。
// 解的是形状匹配 ICP 精修里那种小规模正规方程，退出码 = 失败的检查数。
#include <Eigen/Dense>
#include <cmath>
#include <iostream>

#ifndef EIGEN_MPL2_ONLY
#error "oi::eigen must define EIGEN_MPL2_ONLY"
#endif

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

// 用 LDLT 解对称正定方程组 A x = b，与已知解比较。
void testLdltSolve() {
    Eigen::Matrix3d m;
    m << 4, 1, 0,  //
        1, 3, 1,   //
        0, 1, 2;
    const Eigen::Vector3d expected(0.5, -1.25, 2.0);
    const Eigen::Vector3d b = m * expected;
    const Eigen::Vector3d x = m.ldlt().solve(b);
    CHECK((x - expected).norm() < 1e-12);
}

// 二维刚体变换（旋转 + 平移）作用在点上，结果与手算一致。
void testRigid2D() {
    const double angle = 0.1;
    Eigen::Matrix2d r;
    r << std::cos(angle), -std::sin(angle),  //
        std::sin(angle), std::cos(angle);
    const Eigen::Vector2d t(12.5, -3.0);
    const Eigen::Vector2d p(10.0, 0.0);
    const Eigen::Vector2d q = r * p + t;
    CHECK(std::abs(q.x() - (10.0 * std::cos(angle) + 12.5)) < 1e-12);
    CHECK(std::abs(q.y() - (10.0 * std::sin(angle) - 3.0)) < 1e-12);
}
}  // namespace

int main() {
    testLdltSolve();
    testRigid2D();
    // 版本号在 CMake 配置时已打印；Eigen 3 和 5 的版本宏不同，这里不引用。
    std::cout << "Eigen: " << (g_failures == 0 ? "all tests passed" : "FAILED") << " ("
              << g_failures << " failures)\n";
    return g_failures;
}
