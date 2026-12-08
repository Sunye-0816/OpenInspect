// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "calibrate.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <locale>
#include <opencv2/calib3d.hpp>
#include <opencv2/imgproc.hpp>
#include <sstream>

#include "oi/cv_imgio.h"

namespace oi {
namespace cli {
namespace {

constexpr int kMinViews = 3;

// 转成 8 位灰度图。
cv::Mat toGray8(const cv::Mat& image) {
    cv::Mat gray = image;
    if (image.channels() == 3) {
        cv::cvtColor(image, gray, cv::COLOR_BGR2GRAY);
    } else if (image.channels() == 4) {
        cv::cvtColor(image, gray, cv::COLOR_BGRA2GRAY);
    }
    if (gray.depth() != CV_8U) {
        cv::Mat gray8;
        cv::normalize(gray, gray8, 0, 255, cv::NORM_MINMAX, CV_8U);
        return gray8;
    }
    return gray;
}

// 找棋盘格内角点并精确到亚像素，按行存放（每行 cols 个）。
// 先用 findChessboardCorners，找不到再用 findChessboardCornersSB；两种结果都用 cornerSubPix 精修
// （合成图片上 SB 自带的亚像素结果误差约 0.3 像素，精修后约 0.03 像素）。
// OpenCV 可能从棋盘格的任一角开始排角点，这里统一成：
// 1. 列方向（x）和行方向（y）与图像的 x、y 同手性，即测量平面的 z 轴背向相机；
// 2. 首个角点是首、末两个角点里离图像左上角近的那个。平面坐标系的原点和方向由它决定。
bool findCorners(const cv::Mat& image, const ChessboardSpec& board,
                 std::vector<cv::Point2f>* corners) {
    const cv::Mat gray = toGray8(image);
    const cv::Size pattern(board.cols, board.rows);
    bool found = cv::findChessboardCorners(
        gray, pattern, *corners, cv::CALIB_CB_ADAPTIVE_THRESH | cv::CALIB_CB_NORMALIZE_IMAGE);
    if (!found) {
        found = cv::findChessboardCornersSB(gray, pattern, *corners,
                                            cv::CALIB_CB_NORMALIZE_IMAGE | cv::CALIB_CB_EXHAUSTIVE);
    }
    const auto count = static_cast<std::size_t>(board.cols) * static_cast<std::size_t>(board.rows);
    if (!found || corners->size() != count) return false;

    const auto at = [&](int r, int c) -> cv::Point2f& {
        return (*corners)[static_cast<std::size_t>(r) * static_cast<std::size_t>(board.cols) +
                          static_cast<std::size_t>(c)];
    };
    // 精修窗口取相邻角点最小间距的 1/4（3 到 15 像素），窗口里只有这一个角点。
    double spacing = 1e9;
    for (int r = 0; r < board.rows; ++r) {
        for (int c = 0; c < board.cols; ++c) {
            if (c + 1 < board.cols) spacing = std::min(spacing, cv::norm(at(r, c + 1) - at(r, c)));
            if (r + 1 < board.rows) spacing = std::min(spacing, cv::norm(at(r + 1, c) - at(r, c)));
        }
    }
    const int half = std::clamp(static_cast<int>(std::lround(spacing / 4.0)), 3, 15);
    cv::cornerSubPix(gray, *corners, cv::Size(half, half), cv::Size(-1, -1),
                     cv::TermCriteria(cv::TermCriteria::COUNT + cv::TermCriteria::EPS, 100, 1e-4));

    const cv::Point2f along_row = at(0, board.cols - 1) - at(0, 0);
    const cv::Point2f along_col = at(board.rows - 1, 0) - at(0, 0);
    if (along_row.cross(along_col) < 0) {
        for (int r = 0; r < board.rows; ++r) {
            const auto row = corners->begin() + static_cast<std::ptrdiff_t>(r) * board.cols;
            std::reverse(row, row + board.cols);
        }
    }
    const cv::Point2f first = corners->front();
    const cv::Point2f last = corners->back();
    if (last.dot(last) < first.dot(first)) std::reverse(corners->begin(), corners->end());
    return true;
}

std::string formatNumber(double v, int precision = 6) {
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os.precision(precision);
    os << v;
    return os.str();
}

bool parseBoard(const std::string& text, ChessboardSpec* board) {
    const std::size_t x = text.find('x');
    if (x == std::string::npos) return false;
    std::istringstream cols(text.substr(0, x));
    std::istringstream rows(text.substr(x + 1));
    cols.imbue(std::locale::classic());
    rows.imbue(std::locale::classic());
    int c = 0;
    int r = 0;
    if (!(cols >> c) || !(rows >> r) || !cols.eof() || !rows.eof()) return false;
    board->cols = c;
    board->rows = r;
    return true;
}

bool parseDouble(const std::string& text, double* out) {
    std::istringstream in(text);
    in.imbue(std::locale::classic());
    double v = 0.0;
    if (!(in >> v) || !in.eof()) return false;
    *out = v;
    return true;
}

void printUsage() {
    std::cerr
        << "usage: oi_cli calibrate --board <cols>x<rows> --square <mm> --plane <image> "
           "--out <file> [--camera-id <id>] <image>...\n"
           "  --board   inner corners of the chessboard, e.g. 11x8 (cols and rows must differ)\n"
           "  --square  size of one square in millimetres\n"
           "  --plane   an image of the board lying flat on the measurement plane\n"
           "  --out     calibration file to write\n";
}

}  // namespace

Status calibrateChessboard(const CalibrationViews& views, const ChessboardSpec& board,
                           CameraCalibration* out, CalibrationReport* report) {
    if (out == nullptr) return {StatusCode::kInvalidArgument, "calibrateChessboard: out is null"};
    if (board.cols < 3 || board.rows < 3 || board.cols == board.rows || !(board.square_mm > 0.0) ||
        !std::isfinite(board.square_mm)) {
        return {StatusCode::kInvalidArgument,
                "the chessboard needs at least 3x3 inner corners, different numbers of columns "
                "and rows (so its orientation is unambiguous) and a positive square size"};
    }
    const std::string plane_name = views.plane_name.empty() ? "plane image" : views.plane_name;
    if (views.plane_image.empty()) return {StatusCode::kInvalidArgument, plane_name + " is empty"};
    try {
        const cv::Size size = views.plane_image.size();
        std::vector<cv::Point3f> grid;
        for (int r = 0; r < board.rows; ++r) {
            for (int c = 0; c < board.cols; ++c) {
                grid.emplace_back(static_cast<float>(c * board.square_mm),
                                  static_cast<float>(r * board.square_mm), 0.0f);
            }
        }
        const auto nameOf = [&views](std::size_t i) {
            return i < views.names.size() ? views.names[i] : "image " + std::to_string(i + 1);
        };
        // 先做便宜的检查（尺寸、平面图片），再逐张找角点。
        for (std::size_t i = 0; i < views.images.size(); ++i) {
            if (views.images[i].size() != size) {
                return {StatusCode::kInvalidArgument,
                        nameOf(i) + ": image size differs from the plane image"};
            }
        }
        std::vector<cv::Point2f> plane_corners;
        if (!findCorners(views.plane_image, board, &plane_corners)) {
            return {StatusCode::kInvalidArgument, plane_name + ": no chessboard found"};
        }
        std::vector<std::vector<cv::Point3f>> object_points;
        std::vector<std::vector<cv::Point2f>> image_points;
        CalibrationReport rep;
        for (std::size_t i = 0; i < views.images.size(); ++i) {
            std::vector<cv::Point2f> corners;
            if (!findCorners(views.images[i], board, &corners)) {
                rep.skipped.push_back(nameOf(i));
                continue;
            }
            object_points.push_back(grid);
            image_points.push_back(corners);
        }
        // 平面图片放在最后，标定后取最后一组外参作为测量平面的位置。
        object_points.push_back(grid);
        image_points.push_back(plane_corners);
        rep.views_used = static_cast<int>(object_points.size());
        if (rep.views_used < kMinViews) {
            return {StatusCode::kInvalidArgument,
                    "need at least 3 images with a chessboard including the plane image (10 or "
                    "more recommended), found " +
                        std::to_string(rep.views_used)};
        }

        cv::Mat k;
        cv::Mat dist;
        std::vector<cv::Mat> rvecs;
        std::vector<cv::Mat> tvecs;
        rep.rms_px = cv::calibrateCamera(
            object_points, image_points, size, k, dist, rvecs, tvecs, 0,
            cv::TermCriteria(cv::TermCriteria::COUNT + cv::TermCriteria::EPS, 100, 1e-12));
        std::vector<cv::Point2f> projected;
        cv::projectPoints(grid, rvecs.back(), tvecs.back(), k, dist, projected);
        double sum = 0.0;
        for (std::size_t i = 0; i < projected.size(); ++i) {
            const cv::Point2f d = projected[i] - plane_corners[i];
            sum += static_cast<double>(d.x) * d.x + static_cast<double>(d.y) * d.y;
        }
        rep.plane_rms_px = std::sqrt(sum / static_cast<double>(projected.size()));

        cv::Matx33d rot;
        cv::Rodrigues(rvecs.back(), rot);
        CameraCalibration c;
        c.image_width = size.width;
        c.image_height = size.height;
        c.fx = k.at<double>(0, 0);
        c.fy = k.at<double>(1, 1);
        c.cx = k.at<double>(0, 2);
        c.cy = k.at<double>(1, 2);
        for (int i = 0; i < 5; ++i) c.distortion[static_cast<std::size_t>(i)] = dist.at<double>(i);
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 3; ++j) c.rotation[static_cast<std::size_t>(i * 3 + j)] = rot(i, j);
            c.translation[static_cast<std::size_t>(i)] = tvecs.back().at<double>(i);
        }
        c.rms_px = rep.rms_px;
        c.description = "棋盘格 " + std::to_string(board.cols) + "x" + std::to_string(board.rows) +
                        " 内角点，格子 " + formatNumber(board.square_mm) + " mm，用了 " +
                        std::to_string(rep.views_used) + " 张图片，测量平面取自 " + plane_name;
        // 用读文件时的规则检查结果（旋转矩阵、平面在相机前方等）。
        CameraCalibration checked;
        const Status st = parseCalibration(calibrationToJson(c), &checked);
        if (!st.ok()) {
            return {StatusCode::kInternal, "the calibration result is invalid: " + st.message()};
        }
        *out = checked;
        if (report != nullptr) *report = rep;
        return Status::Ok();
    } catch (const cv::Exception& e) {
        return {StatusCode::kInternal, std::string("calibration failed: ") + e.what()};
    } catch (const std::exception& e) {
        return {StatusCode::kInternal, std::string("calibration failed: ") + e.what()};
    }
}

int runCalibrateCommand(const std::vector<std::string>& args) {
    ChessboardSpec board;
    std::string plane_path;
    std::string out_path;
    std::string camera_id;
    std::vector<std::string> image_paths;
    bool have_board = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        const bool has_value = i + 1 < args.size();
        if (a == "--board" && has_value) {
            have_board = parseBoard(args[++i], &board);
            if (!have_board) {
                std::cerr << "error: --board expects <cols>x<rows>, e.g. 11x8\n";
                return 1;
            }
        } else if (a == "--square" && has_value) {
            if (!parseDouble(args[++i], &board.square_mm)) {
                std::cerr << "error: --square expects a number of millimetres\n";
                return 1;
            }
        } else if (a == "--plane" && has_value) {
            plane_path = args[++i];
        } else if (a == "--out" && has_value) {
            out_path = args[++i];
        } else if (a == "--camera-id" && has_value) {
            camera_id = args[++i];
        } else if (a.size() > 2 && a.compare(0, 2, "--") == 0) {
            std::cerr << "error: unknown or incomplete option " << a << "\n";
            printUsage();
            return 1;
        } else {
            image_paths.push_back(a);
        }
    }
    if (!have_board || !(board.square_mm > 0.0) || plane_path.empty() || out_path.empty()) {
        printUsage();
        return 1;
    }

    namespace fs = std::filesystem;
    CalibrationViews views;
    for (const auto& path : image_paths) {
        cv::Mat image;
        const Status st = readImageFile(path, &image, cv::IMREAD_GRAYSCALE);
        if (!st.ok()) {
            std::cerr << "error: " << st.message() << "\n";
            return 1;
        }
        views.images.push_back(image);
        views.names.push_back(fs::u8path(path).filename().u8string());
    }
    Status st = readImageFile(plane_path, &views.plane_image, cv::IMREAD_GRAYSCALE);
    if (!st.ok()) {
        std::cerr << "error: " << st.message() << "\n";
        return 1;
    }
    views.plane_name = fs::u8path(plane_path).filename().u8string();

    CameraCalibration calib;
    CalibrationReport report;
    st = calibrateChessboard(views, board, &calib, &report);
    if (!st.ok()) {
        std::cerr << "error: " << st.message() << "\n";
        return 1;
    }
    calib.camera_id = camera_id;

    std::cout << "images: " << report.views_used - 1 << " used plus the plane image";
    if (!report.skipped.empty()) {
        std::cout << ", " << report.skipped.size() << " skipped (no chessboard found):";
        for (const auto& name : report.skipped) std::cout << " " << name;
    }
    std::cout << "\nrms: " << formatNumber(report.rms_px, 4) << " px (all images), "
              << formatNumber(report.plane_rms_px, 4) << " px (plane image)\n";
    std::cout << "intrinsics: fx=" << formatNumber(calib.fx, 8)
              << " fy=" << formatNumber(calib.fy, 8) << " cx=" << formatNumber(calib.cx, 8)
              << " cy=" << formatNumber(calib.cy, 8) << "\n";
    std::cout << "distortion: k1=" << formatNumber(calib.distortion[0])
              << " k2=" << formatNumber(calib.distortion[1])
              << " p1=" << formatNumber(calib.distortion[2])
              << " p2=" << formatNumber(calib.distortion[3])
              << " k3=" << formatNumber(calib.distortion[4]) << "\n";

    try {
        std::ofstream file(fs::u8path(out_path), std::ios::binary);
        file << calibrationToJson(calib);
        if (!file) {
            std::cerr << "error: cannot write " << out_path << "\n";
            return 1;
        }
    } catch (const std::exception& e) {
        std::cerr << "error: cannot write " << out_path << ": " << e.what() << "\n";
        return 1;
    }
    std::cout << "written: " << out_path << "\n";
    return 0;
}

}  // namespace cli
}  // namespace oi
