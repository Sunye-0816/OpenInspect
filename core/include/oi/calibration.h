// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 相机标定：读写标定文件，以及图像像素坐标和测量平面毫米坐标的互相换算。
// 本文件是契约文件（见 AGENTS.md 第 3 节）；文件格式见 docs/ARCHITECTURE.md 的“标定文件”一节。
// 插件会把 CameraCalibration 传给 oi_core，所以不兼容地修改它时要把 OI_PLUGIN_ABI_VERSION 加一。
#pragma once

#include <array>
#include <string>

#include "oi/status.h"
#include "oi/types.h"

namespace oi {

// 一台相机对一个测量平面的标定结果。
//
// 相机模型与 OpenCV 的 calibrateCamera 相同：针孔模型，加径向畸变 k1、k2、k3 和切向畸变 p1、p2。
// 像素坐标的约定与 Pose2D 相同：原点在左上角像素的中心，x 向右，y 向下。
// 测量平面坐标系由标定时平放在测量平面上的标定板确定，单位毫米，平面上 z = 0。
// 平面上的点 P = (x, y, 0) 在相机坐标系中为 R·P + t，再按针孔和畸变模型投影到像素。
struct CameraCalibration {
    // 可选。非空时应与 Image::camera_id 一致。
    std::string camera_id;
    // 标定时的图像尺寸（像素），用来核对输入图像。
    int image_width = 0;
    int image_height = 0;
    // 焦距和主点（像素）。
    double fx = 0.0;
    double fy = 0.0;
    double cx = 0.0;
    double cy = 0.0;
    // 畸变系数，顺序与 OpenCV 相同：k1, k2, p1, p2, k3。
    std::array<double, 5> distortion{};
    // 旋转矩阵 R，按行存放；必须是行列式为 1 的正交矩阵。
    std::array<double, 9> rotation{};
    // 平移 t（毫米）。
    std::array<double, 3> translation{};
    // 标定时的重投影误差（像素），只做记录。
    double rms_px = 0.0;
    // 可选的说明，例如标定板规格和标定日期。
    std::string description;
};

// 解析标定文件的 JSON 文本，并检查数值是否合理（全部有限、焦距为正、旋转矩阵正交、
// 测量平面在相机前方等）。失败时 *out 保持不变，返回的 Status 写明原因，JSON 语法错误带行号和列号。
Status parseCalibration(const std::string& json_text, CameraCalibration* out);

// 读取标定文件，路径是 UTF-8。
Status loadCalibrationFile(const std::string& utf8_path, CameraCalibration* out);

// 写成标定文件的 JSON 文本。数值按 17 位有效数字写出，用 parseCalibration 读回来与原值相同。
std::string calibrationToJson(const CameraCalibration& calib);

// 图像像素坐标（原始图像，含畸变）换算成测量平面坐标（毫米）。
// 去畸变不收敛、视线与平面平行或交点在相机后方时返回 false，*plane_mm 保持不变。
bool pixelToPlane(const CameraCalibration& calib, const Point2D& pixel, Point2D* plane_mm);

// 测量平面坐标（毫米）换算成图像像素坐标（含畸变）。点在相机后方时返回 false，*pixel 保持不变。
bool planeToPixel(const CameraCalibration& calib, const Point2D& plane_mm, Point2D* pixel);

}  // namespace oi
