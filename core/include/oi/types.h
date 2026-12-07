// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// Shared data structures passed between operators. This file is a CONTRACT:
// changing it changes the plugin ABI (see AGENTS.md section 3).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace oi {

enum class PixelDepth : std::uint8_t { kU8, kU16, kF32 };

// Image buffer. Core does not depend on OpenCV; plugins convert with a zero-copy cv::Mat view.
struct Image {
    std::shared_ptr<std::uint8_t[]> data;
    int width = 0;
    int height = 0;
    int channels = 1;
    PixelDepth depth = PixelDepth::kU8;
    std::size_t stride = 0;  // bytes per row
    std::int64_t timestamp_ns = 0;
    std::string camera_id;
    std::string calibration_id;  // key into the calibration store; empty = uncalibrated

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

// Region of interest: axis-aligned rect, rotated rect, polygon or mask.
struct Region {
    enum class Kind : std::uint8_t { kRect, kRotatedRect, kPolygon, kMask };
    Kind kind = Kind::kRect;
    double cx = 0.0, cy = 0.0, width = 0.0, height = 0.0, angle_deg = 0.0;  // rect / rotated rect
    std::vector<Point2D> polygon;                                           // polygon
    Image mask;                                                             // mask (U8, 0/255)
};

// 2D pose. Pixel values are always set; physical values only when the image is calibrated.
struct Pose2D {
    double x_px = 0.0, y_px = 0.0;
    double x_mm = 0.0, y_mm = 0.0;
    bool has_physical = false;
    double angle_deg = 0.0;
    double scale = 1.0;
    double score = 0.0;
};

struct Detection {
    int class_id = -1;
    std::string class_name;
    float confidence = 0.0f;
    Region box;  // kRect or kRotatedRect
    Image mask;  // optional instance mask (empty when not segmented)
};

enum class Verdict : std::uint8_t { kUnknown, kPass, kFail };

struct Measurement {
    std::string name;
    double value = 0.0;
    std::string unit;  // "px", "mm", "deg", ...
    double lower = 0.0;
    double upper = 0.0;
    Verdict verdict = Verdict::kUnknown;
};

struct AnomalyResult {
    float score = 0.0f;  // image-level anomaly score
    Image heatmap;       // F32, same size as the input or downscaled
};

// Everything that can be stored in a Context slot or an operator port.
using Value = std::variant<std::monostate, bool, std::int64_t, double, std::string, Image, Region,
                           Pose2D, std::vector<Pose2D>, std::vector<Detection>,
                           std::vector<Measurement>, AnomalyResult>;

}  // namespace oi
