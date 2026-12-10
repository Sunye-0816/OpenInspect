// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi::model_input（oi/model_input.h）单元测试：覆盖 detect.rf_detr 测试未覆盖的通道组合、
// 多通道 U16、F32 多通道、gray 与非正方形缩放、行填充 stride、缓冲区复用及各类 init/preprocess
// 错误。 退出码 = 失败的检查数。
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <opencv2/imgproc.hpp>
#include <string>
#include <vector>

#include "oi/cv_bridge.h"
#include "oi/model_input.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

bool near(double a, double b, double tol = 1e-5) {
    return std::isfinite(a) && std::fabs(a - b) <= tol;
}

oi::ModelMeta makeMeta(int w, int h, int ch, const std::string& color,
                       std::vector<double> mean = {}, std::vector<double> stddev = {}) {
    oi::ModelMeta m;
    m.name = "test-model";
    m.task = "anomaly";
    m.architecture = "dinomaly-small";
    m.license = "Apache-2.0";
    m.input_width = w;
    m.input_height = h;
    m.input_channels = ch;
    m.color = color;
    m.resize = "stretch";
    m.mean =
        mean.empty() ? std::vector<double>(static_cast<std::size_t>(ch), 0.0) : std::move(mean);
    m.stddev =
        stddev.empty() ? std::vector<double>(static_cast<std::size_t>(ch), 1.0) : std::move(stddev);
    return m;
}

void testBgrAndGrayExtraChannelBranches() {
    // 1. 1 通道 U8 -> bgr 模型（COLOR_GRAY2BGR）。
    {
        oi::ModelInputPreprocessor pre;
        oi::Tensor out;
        CHECK(pre.init(makeMeta(2, 2, 3, "bgr"), "input", &out).ok());
        CHECK(pre.initialized() && pre.elementCount() == 12);
        const float* initial_ptr = out.data.data();

        oi::Image gray = oi::Image::allocate(2, 2, 1, oi::PixelDepth::kU8);
        gray.data[0] = 0;
        gray.data[1] = 51;
        gray.data[2] = 153;
        gray.data[3] = 255;

        CHECK(pre.preprocess(gray, &out).ok());
        CHECK(out.data.data() == initial_ptr);
        for (int c = 0; c < 3; ++c) {
            CHECK(near(out.data[static_cast<std::size_t>(c) * 4 + 0], 0.0, 1e-6));
            CHECK(near(out.data[static_cast<std::size_t>(c) * 4 + 1], 51.0 / 255.0, 1e-6));
            CHECK(near(out.data[static_cast<std::size_t>(c) * 4 + 2], 153.0 / 255.0, 1e-6));
            CHECK(near(out.data[static_cast<std::size_t>(c) * 4 + 3], 1.0, 1e-6));
        }

        // 2. 4 通道 U8 BGRA -> bgr 模型（COLOR_BGRA2BGR，丢弃 Alpha，不换 BGR 顺序）。
        oi::Image bgra = oi::Image::allocate(2, 2, 4, oi::PixelDepth::kU8);
        for (int p = 0; p < 4; ++p) {
            bgra.data[static_cast<std::size_t>(p) * 4 + 0] = 51;   // B
            bgra.data[static_cast<std::size_t>(p) * 4 + 1] = 102;  // G
            bgra.data[static_cast<std::size_t>(p) * 4 + 2] = 204;  // R
            bgra.data[static_cast<std::size_t>(p) * 4 + 3] = 77;   // A
        }
        CHECK(pre.preprocess(bgra, &out).ok());
        // 两次连续调用复用同一块预分配张量内存。
        CHECK(out.data.data() == initial_ptr);
        for (int p = 0; p < 4; ++p) {
            CHECK(near(out.data[0 * 4 + static_cast<std::size_t>(p)], 51.0 / 255.0, 1e-6));
            CHECK(near(out.data[1 * 4 + static_cast<std::size_t>(p)], 102.0 / 255.0, 1e-6));
            CHECK(near(out.data[2 * 4 + static_cast<std::size_t>(p)], 204.0 / 255.0, 1e-6));
        }
    }

    // 3. 4 通道 U8 BGRA -> gray 模型（COLOR_BGRA2GRAY）。
    {
        oi::ModelInputPreprocessor pre;
        oi::Tensor out;
        CHECK(pre.init(makeMeta(2, 2, 1, "gray", {0.2}, {0.5}), "img", &out).ok());
        CHECK(out.name == "img");
        CHECK((out.shape == std::vector<std::int64_t>{1, 1, 2, 2}));

        oi::Image bgra = oi::Image::allocate(2, 2, 4, oi::PixelDepth::kU8);
        const std::uint8_t px[16] = {10,  80, 200, 128, 30, 120, 60,  255,
                                     255, 0,  0,   0,   0,  255, 255, 42};
        for (int i = 0; i < 16; ++i) bgra.data[i] = px[i];

        cv::Mat f32;
        oi::toMat(bgra).convertTo(f32, CV_32F, 1.0 / 255.0);
        cv::Mat want_gray;
        cv::cvtColor(f32, want_gray, cv::COLOR_BGRA2GRAY);

        CHECK(pre.preprocess(bgra, &out).ok());
        for (int y = 0; y < 2; ++y) {
            for (int x = 0; x < 2; ++x) {
                const float want = (want_gray.at<float>(y, x) - 0.2f) / 0.5f;
                CHECK(near(out.data[static_cast<std::size_t>(y) * 2 + static_cast<std::size_t>(x)],
                           want, 1e-6));
            }
        }
    }
}

void testMultiChannelU16F32AndPaddedStride() {
    // 1. 3 通道 U16 BGR 带行填充 stride -> rgb 模型。
    {
        oi::ModelInputPreprocessor pre;
        oi::Tensor out;
        CHECK(pre.init(makeMeta(2, 2, 3, "rgb"), "input", &out).ok());

        // 手动构造行步长大于 width * 3 * sizeof(uint16_t) 的图像，检查逐行指针处理正确。
        oi::Image img;
        img.width = 2;
        img.height = 2;
        img.channels = 3;
        img.depth = oi::PixelDepth::kU16;
        img.stride = 2 * 3 * sizeof(std::uint16_t) + 8;  // 每行尾部多 8 字节填充
        img.data.reset(new std::uint8_t[img.stride * 2](), std::default_delete<std::uint8_t[]>());

        auto setPixel = [&](int x, int y, std::uint16_t b, std::uint16_t g, std::uint16_t r) {
            auto* row = reinterpret_cast<std::uint16_t*>(img.data.get() +
                                                         static_cast<std::size_t>(y) * img.stride);
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = r;
        };
        setPixel(0, 0, 257 * 10, 257 * 50 + 256, 65535);  // B=10, G=50, R=255
        setPixel(1, 0, 256, 257 * 100, 257 * 200);        // B=0, G=100, R=200
        setPixel(0, 1, 257 * 255, 0, 257 * 128 + 100);    // B=255, G=0, R=128
        setPixel(1, 1, 257 * 20, 257 * 40, 257 * 60);     // B=20, G=40, R=60

        CHECK(pre.preprocess(img, &out).ok());
        // NCHW RGB: (0,0) -> R=1.0, G=50/255, B=10/255; (0,1) -> R=128/255, G=0, B=1.0
        CHECK(near(out.data[0 * 4 + 0], 1.0, 1e-6));
        CHECK(near(out.data[1 * 4 + 0], 50.0 / 255.0, 1e-6));
        CHECK(near(out.data[2 * 4 + 0], 10.0 / 255.0, 1e-6));
        CHECK(near(out.data[0 * 4 + 1], 200.0 / 255.0, 1e-6));
        CHECK(near(out.data[2 * 4 + 1], 0.0, 1e-6));
        CHECK(near(out.data[0 * 4 + 2], 128.0 / 255.0, 1e-6));
        CHECK(near(out.data[2 * 4 + 2], 1.0, 1e-6));
    }

    // 2. 3 通道 F32 BGR 与 4 通道 F32 BGRA -> rgb 模型（原样不除 255）。
    {
        oi::ModelInputPreprocessor pre;
        oi::Tensor out;
        CHECK(pre.init(makeMeta(2, 1, 3, "rgb"), "input", &out).ok());

        oi::Image f32_bgra = oi::Image::allocate(2, 1, 4, oi::PixelDepth::kF32);
        auto* p = reinterpret_cast<float*>(f32_bgra.data.get());
        p[0] = 0.1f;
        p[1] = 0.2f;
        p[2] = 0.8f;
        p[3] = 0.99f;
        p[4] = 0.3f;
        p[5] = 0.4f;
        p[6] = 0.5f;
        p[7] = 0.0f;

        CHECK(pre.preprocess(f32_bgra, &out).ok());
        CHECK(near(out.data[0], 0.8, 1e-6) && near(out.data[1], 0.5, 1e-6));  // R
        CHECK(near(out.data[2], 0.2, 1e-6) && near(out.data[3], 0.4, 1e-6));  // G
        CHECK(near(out.data[4], 0.1, 1e-6) && near(out.data[5], 0.3, 1e-6));  // B
    }
}

void testNonSquareGrayResize() {
    // 5x3 单通道 U8 -> 6x2 gray 模型，对照手工 cv::resize(INTER_LINEAR) + 归一化。
    oi::ModelInputPreprocessor pre;
    oi::Tensor out;
    CHECK(pre.init(makeMeta(6, 2, 1, "gray", {0.5}, {0.25}), "input", &out).ok());

    oi::Image img = oi::Image::allocate(5, 3, 1, oi::PixelDepth::kU8);
    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 5; ++x) {
            img.data[static_cast<std::size_t>(y) * 5 + static_cast<std::size_t>(x)] =
                static_cast<std::uint8_t>(20 + x * 40 + y * 30);
        }
    }

    cv::Mat f32, resized;
    oi::toMat(img).convertTo(f32, CV_32F, 1.0 / 255.0);
    cv::resize(f32, resized, cv::Size(6, 2), 0.0, 0.0, cv::INTER_LINEAR);

    CHECK(pre.preprocess(img, &out).ok());
    CHECK((out.shape == std::vector<std::int64_t>{1, 1, 2, 6}));
    CHECK(out.data.size() == 12);
    for (int y = 0; y < 2; ++y) {
        for (int x = 0; x < 6; ++x) {
            const float want = (resized.at<float>(y, x) - 0.5f) / 0.25f;
            CHECK(near(out.data[static_cast<std::size_t>(y) * 6 + static_cast<std::size_t>(x)],
                       want, 1e-6));
        }
    }
}

void testInitAndPreprocessErrors() {
    oi::ModelInputPreprocessor pre;
    oi::Tensor out;

    // 未初始化直接 preprocess -> kFailedPrecondition。
    oi::Image img = oi::Image::allocate(4, 4, 3, oi::PixelDepth::kU8);
    CHECK(pre.preprocess(img, &out).code() == oi::StatusCode::kFailedPrecondition);

    // init() 各类非法配置。
    {
        auto m = makeMeta(4, 4, 3, "rgb");
        m.resize = "letterbox";
        CHECK(pre.init(m).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        auto m = makeMeta(4, 4, 3, "rgba");
        CHECK(pre.init(m).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        auto m = makeMeta(4, 4, 3, "gray");
        CHECK(pre.init(m).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        auto m = makeMeta(0, 4, 3, "rgb");
        CHECK(pre.init(m).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        auto m = makeMeta(4, 4, 3, "rgb", {0.0, 0.0}, {1.0, 1.0, 1.0});
        CHECK(pre.init(m).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        auto m = makeMeta(4, 4, 3, "rgb", {0.0, 0.0, 0.0}, {1.0, 0.0, 1.0});
        CHECK(pre.init(m).code() == oi::StatusCode::kInvalidArgument);
    }
    {
        auto m = makeMeta(4, 4, 3, "rgb", {std::numeric_limits<double>::quiet_NaN(), 0.0, 0.0},
                          {1.0, 1.0, 1.0});
        CHECK(pre.init(m).code() == oi::StatusCode::kInvalidArgument);
    }

    // 正常 init 后再传非法 meta 失败，initialized() 必须回到 false。
    CHECK(pre.init(makeMeta(4, 4, 3, "rgb"), "input", &out).ok());
    CHECK(pre.initialized());
    auto bad = makeMeta(4, 4, 3, "rgb");
    bad.resize = "crop";
    CHECK(pre.init(bad).code() == oi::StatusCode::kInvalidArgument);
    CHECK(!pre.initialized());

    // 重新正常 init，检查 preprocess() 错误分支。
    CHECK(pre.init(makeMeta(4, 4, 3, "rgb"), "input", &out).ok());
    CHECK(pre.preprocess(img, nullptr).code() == oi::StatusCode::kInvalidArgument);
    CHECK(pre.preprocess(oi::Image{}, &out).code() == oi::StatusCode::kInvalidArgument);
    CHECK(pre.preprocess(oi::Image::allocate(4, 4, 2, oi::PixelDepth::kU8), &out).code() ==
          oi::StatusCode::kInvalidArgument);
    oi::Image bad_depth = oi::Image::allocate(4, 4, 3, oi::PixelDepth::kU8);
    bad_depth.depth = static_cast<oi::PixelDepth>(99);
    CHECK(pre.preprocess(bad_depth, &out).code() == oi::StatusCode::kInvalidArgument);
}

}  // namespace

int main() {
    testBgrAndGrayExtraChannelBranches();
    testMultiChannelU16F32AndPaddedStride();
    testNonSquareGrayResize();
    testInitAndPreprocessErrors();

    std::cout << (g_failures == 0 ? "all oi::model_input tests passed" : "FAILED") << " ("
              << g_failures << " failures)\n";
    return g_failures;
}
