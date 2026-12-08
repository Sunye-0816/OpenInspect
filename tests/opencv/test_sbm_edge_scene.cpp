// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// third_party/shape_based_matching 的 Scene_edge::query 边界检查单元测试。
// 验证负坐标、超界坐标、极大值与 NaN 均返回 valid == false，边界内坐标返回对应像素的点和法向。
// 退出码 = 失败的检查数。

#include <cstddef>
#include <iostream>
#include <limits>
#include <vector>

#include "cuda_icp/scene/edge_scene/edge_scene.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

void testSceneEdgeQueryBounds() {
    constexpr std::size_t kW = 8;
    constexpr std::size_t kH = 8;
    std::vector<Vec2f> pcd(kW * kH);
    std::vector<Vec2f> normal(kW * kH);
    for (std::size_t y = 0; y < kH; ++y) {
        for (std::size_t x = 0; x < kW; ++x) {
            const std::size_t idx = x + y * kW;
            // 每个像素放一个唯一的有效点（pcd.x >= 0）与对应法向。
            pcd[idx] = Vec2f(static_cast<float>(x) + 0.125f, static_cast<float>(y) + 0.25f);
            normal[idx] = Vec2f(static_cast<float>(x) * 0.1f, static_cast<float>(y) * 0.1f + 1.0f);
        }
    }

    Scene_edge scene;
    scene.width = kW;
    scene.height = kH;
    scene.pcd_ptr = pcd.data();
    scene.normal_ptr = normal.data();

    const float nan = std::numeric_limits<float>::quiet_NaN();
    const std::vector<Vec2f> invalid_pts = {
        Vec2f(-1.0f, 0.0f), Vec2f(0.0f, -1.0f), Vec2f(-3.0f, 2.0f), Vec2f(2.0f, -3.0f),
        Vec2f(8.0f, 0.0f),  Vec2f(0.0f, 8.0f),  Vec2f(1e30f, 0.0f), Vec2f(nan, 0.0f),
    };
    for (const Vec2f& q : invalid_pts) {
        Vec2f dst_p;
        Vec2f dst_n;
        bool valid = true;
        scene.query(q, dst_p, dst_n, valid);
        if (valid) {
            std::cerr << "expected invalid for query(" << q.x << ", " << q.y << "), got valid ("
                      << dst_p.x << ", " << dst_p.y << ")\n";
        }
        CHECK(!valid);
    }

    struct ValidCase {
        Vec2f query;
        std::size_t expect_x;
        std::size_t expect_y;
    };
    const std::vector<ValidCase> valid_cases = {
        {Vec2f(0.0f, 0.0f), 0, 0},
        {Vec2f(-0.4f, 0.0f), 0, 0},
        {Vec2f(7.4f, 7.4f), 7, 7},
    };
    for (const ValidCase& c : valid_cases) {
        Vec2f dst_p;
        Vec2f dst_n;
        bool valid = false;
        scene.query(c.query, dst_p, dst_n, valid);
        CHECK(valid);
        const std::size_t idx = c.expect_x + c.expect_y * kW;
        CHECK(dst_p.x == pcd[idx].x && dst_p.y == pcd[idx].y);
        CHECK(dst_n.x == normal[idx].x && dst_n.y == normal[idx].y);
    }
}

}  // namespace

int main() {
    testSceneEdgeQueryBounds();
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
