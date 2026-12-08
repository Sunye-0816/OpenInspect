// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli calibrate：用棋盘格图片标定相机内参、畸变和测量平面，写出标定文件（格式见
// docs/ARCHITECTURE.md）。 只在带 OpenCV 时编译。
#pragma once

#include <opencv2/core.hpp>
#include <string>
#include <vector>

#include "oi/calibration.h"
#include "oi/status.h"

namespace oi {
namespace cli {

// 棋盘格规格：内角点的列数、行数和格子边长（毫米）。列数和行数必须不同，这样棋盘格的方向是唯一的。
struct ChessboardSpec {
    int cols = 0;
    int rows = 0;
    double square_mm = 0.0;
};

// 标定用的图片：若干张不同姿态的标定板图片，加一张平放在测量平面上的标定板图片（也参与内参标定）。
// 图片可以是灰度或彩色，尺寸必须相同。
struct CalibrationViews {
    std::vector<cv::Mat> images;
    std::vector<std::string> names;  // 每张图片的名字，只用于报告，可以少于 images
    cv::Mat plane_image;
    std::string plane_name;
};

struct CalibrationReport {
    int views_used = 0;                // 参与标定的图片数（含平面图片）
    std::vector<std::string> skipped;  // 没找到棋盘格的图片
    double rms_px = 0.0;               // 全部图片的重投影误差（像素）
    double plane_rms_px = 0.0;         // 平面图片的重投影误差（像素）
};

// 找棋盘格角点，标定内参和畸变（k1、k2、p1、p2、k3），并以平面图片里的标定板确定测量平面坐标系
// （单位毫米）：
// - x 沿一行角点（cols 个）的方向，y 沿一列角点（rows 个）的方向，与图像的 x、y 同手性，z
// 轴背向相机；
// - 满足上一条的排法有两种，原点分别在对角的两个内角点上，取其中离图像左上角近的那个。
// 平面图片里让一行角点大致水平时，原点就是左上角的内角点，x 向右，y 向下，与图像一致。
// 至少要有 3 张找到棋盘格的图片（含平面图片），建议 10 张以上并覆盖整个视野。
Status calibrateChessboard(const CalibrationViews& views, const ChessboardSpec& board,
                           CameraCalibration* out, CalibrationReport* report);

// 命令行入口，args 是 "calibrate" 之后的参数，返回退出码（0 成功，1 出错）。
int runCalibrateCommand(const std::vector<std::string>& args);

}  // namespace cli
}  // namespace oi
