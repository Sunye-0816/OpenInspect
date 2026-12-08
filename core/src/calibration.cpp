// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标定文件的读写和坐标换算（oi/calibration.h）。只用标准 C++，不依赖 OpenCV；
// 相机模型与 OpenCV 的 projectPoints 相同，测试里和 OpenCV 对拍。
#include "oi/calibration.h"

#include <cmath>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <locale>
#include <set>
#include <sstream>
#include <string>

#include "json.h"

namespace oi {
namespace {

constexpr const char* kFormatName = "openinspect.calibration";
constexpr std::int64_t kFormatVersion = 1;
constexpr const char* kModelPinhole = "pinhole";
// 旋转矩阵正交性的容差。
constexpr double kRotationTolerance = 1e-6;
// 去畸变（牛顿迭代）的最多次数和收敛判据（归一化坐标）。
constexpr int kUndistortMaxIterations = 50;
constexpr double kUndistortTolerance = 1e-14;
constexpr double kUndistortMaxResidual = 1e-10;

Status invalid(const json::Value& at, const std::string& message) {
    return {StatusCode::kInvalidArgument, at.position() + ": " + message};
}

Status checkKeys(const json::Value& object, const std::set<std::string>& allowed,
                 const std::string& what) {
    for (const auto& member : object.asObject()) {
        if (allowed.count(member.first) == 0) {
            return invalid(member.second, "unknown key \"" + member.first + "\" in " + what);
        }
    }
    return Status::Ok();
}

// 取对象里必填的键。
Status require(const json::Value& object, const char* key, const std::string& what,
               const json::Value** out) {
    const json::Value* v = object.find(key);
    if (v == nullptr) return invalid(object, what + " needs \"" + key + "\"");
    *out = v;
    return Status::Ok();
}

Status requireObject(const json::Value& object, const char* key, const std::string& what,
                     const json::Value** out) {
    Status st = require(object, key, what, out);
    if (!st.ok()) return st;
    if (!(*out)->isObject())
        return invalid(**out, "\"" + std::string(key) + "\" must be an object");
    return Status::Ok();
}

Status readFinite(const json::Value& v, const std::string& name, double* out) {
    if (!v.isNumber() || !std::isfinite(v.asDouble())) {
        return invalid(v, "\"" + name + "\" must be a finite number");
    }
    *out = v.asDouble();
    return Status::Ok();
}

Status readNumber(const json::Value& object, const char* key, const std::string& what,
                  double* out) {
    const json::Value* v = nullptr;
    Status st = require(object, key, what, &v);
    if (!st.ok()) return st;
    return readFinite(*v, key, out);
}

template <std::size_t N>
Status readNumbers(const json::Value& object, const char* key, const std::string& what,
                   std::array<double, N>* out) {
    const json::Value* v = nullptr;
    Status st = require(object, key, what, &v);
    if (!st.ok()) return st;
    if (!v->isArray() || v->asArray().size() != N) {
        return invalid(*v, "\"" + std::string(key) + "\" must be an array of " + std::to_string(N) +
                               " numbers");
    }
    for (std::size_t i = 0; i < N; ++i) {
        st = readFinite(v->asArray()[i], key, &(*out)[i]);
        if (!st.ok()) return st;
    }
    return Status::Ok();
}

Status readSize(const json::Value& object, const char* key, int* out) {
    const json::Value* v = nullptr;
    Status st = require(object, key, "\"image_size\"", &v);
    if (!st.ok()) return st;
    if (!v->isInt() || v->asInt() <= 0 || v->asInt() > 1000000) {
        return invalid(*v, "\"" + std::string(key) + "\" must be a positive integer");
    }
    *out = static_cast<int>(v->asInt());
    return Status::Ok();
}

// R 的第 col 列。
double rot(const CameraCalibration& c, int row, int col) {
    return c.rotation[static_cast<std::size_t>(row * 3 + col)];
}

// 检查 R 是行列式为 1 的正交矩阵。
bool isRotation(const CameraCalibration& c) {
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            double dot = 0.0;
            for (int k = 0; k < 3; ++k) dot += rot(c, i, k) * rot(c, j, k);
            if (std::fabs(dot - (i == j ? 1.0 : 0.0)) > kRotationTolerance) return false;
        }
    }
    const double det = rot(c, 0, 0) * (rot(c, 1, 1) * rot(c, 2, 2) - rot(c, 1, 2) * rot(c, 2, 1)) -
                       rot(c, 0, 1) * (rot(c, 1, 0) * rot(c, 2, 2) - rot(c, 1, 2) * rot(c, 2, 0)) +
                       rot(c, 0, 2) * (rot(c, 1, 0) * rot(c, 2, 1) - rot(c, 1, 1) * rot(c, 2, 0));
    return det > 0.0;
}

// 相机坐标系里从原点出发、方向为 (x, y, 1) 的视线与测量平面的交点参数 s（交点为 s·(x, y, 1)）。
// 平面的法向是 R 的第三列 n，平面上的点满足 n·P = n·t。视线与平面平行时返回 false。
bool intersectPlane(const CameraCalibration& c, double x, double y, double* s) {
    const double nx = rot(c, 0, 2), ny = rot(c, 1, 2), nz = rot(c, 2, 2);
    const double denom = nx * x + ny * y + nz;
    const double numer = nx * c.translation[0] + ny * c.translation[1] + nz * c.translation[2];
    if (std::fabs(denom) < 1e-12) return false;
    *s = numer / denom;
    return std::isfinite(*s);
}

// 归一化坐标 (x, y) 加上畸变。
void distort(const CameraCalibration& c, double x, double y, double* xd, double* yd) {
    const double k1 = c.distortion[0], k2 = c.distortion[1], p1 = c.distortion[2],
                 p2 = c.distortion[3], k3 = c.distortion[4];
    const double r2 = x * x + y * y;
    const double radial = 1.0 + r2 * (k1 + r2 * (k2 + r2 * k3));
    *xd = x * radial + 2.0 * p1 * x * y + p2 * (r2 + 2.0 * x * x);
    *yd = y * radial + p1 * (r2 + 2.0 * y * y) + 2.0 * p2 * x * y;
}

// 去畸变：求 (x, y) 使 distort(x, y) = (xd, yd)。用牛顿迭代，从 (xd, yd) 出发。
// 不收敛，或者解落在畸变模型折返的区域（径向因子不为正、雅可比行列式不为正）时返回 false。
bool undistort(const CameraCalibration& c, double xd, double yd, double* x_out, double* y_out) {
    const double k1 = c.distortion[0], k2 = c.distortion[1], p1 = c.distortion[2],
                 p2 = c.distortion[3], k3 = c.distortion[4];
    double x = xd;
    double y = yd;
    for (int iter = 0; iter < kUndistortMaxIterations; ++iter) {
        const double r2 = x * x + y * y;
        const double radial = 1.0 + r2 * (k1 + r2 * (k2 + r2 * k3));
        const double dradial = k1 + r2 * (2.0 * k2 + 3.0 * k3 * r2);  // d(radial)/d(r2)
        double fx = 0.0;
        double fy = 0.0;
        distort(c, x, y, &fx, &fy);
        fx -= xd;
        fy -= yd;
        const double j11 = radial + 2.0 * x * x * dradial + 2.0 * p1 * y + 6.0 * p2 * x;
        const double j12 = 2.0 * x * y * dradial + 2.0 * p1 * x + 2.0 * p2 * y;
        const double j21 = j12;
        const double j22 = radial + 2.0 * y * y * dradial + 6.0 * p1 * y + 2.0 * p2 * x;
        const double det = j11 * j22 - j12 * j21;
        if (!(det > 0.0) || !(radial > 0.0)) return false;
        const double dx = (j22 * fx - j12 * fy) / det;
        const double dy = (j11 * fy - j21 * fx) / det;
        x -= dx;
        y -= dy;
        if (!std::isfinite(x) || !std::isfinite(y)) return false;
        if (std::fabs(dx) + std::fabs(dy) <=
            kUndistortTolerance * (1.0 + std::fabs(x) + std::fabs(y))) {
            break;
        }
    }
    double rx = 0.0;
    double ry = 0.0;
    distort(c, x, y, &rx, &ry);
    if (std::fabs(rx - xd) + std::fabs(ry - yd) > kUndistortMaxResidual) return false;
    *x_out = x;
    *y_out = y;
    return true;
}

std::string formatDouble(double v) {
    if (!std::isfinite(v)) return "null";  // JSON 没有 NaN 和无穷大；读回时会报错
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os.precision(17);
    os << v;
    return os.str();
}

std::string quote(const std::string& s) {
    std::string out = "\"";
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += ch;
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c < 0x20) {
            const char* hex = "0123456789abcdef";
            out += "\\u00";
            out += hex[c >> 4];
            out += hex[c & 0x0f];
        } else {
            out += ch;  // UTF-8 原样保留
        }
    }
    out += '"';
    return out;
}

template <std::size_t N>
std::string formatArray(const std::array<double, N>& values) {
    std::string out = "[";
    for (std::size_t i = 0; i < N; ++i) {
        if (i > 0) out += ", ";
        out += formatDouble(values[i]);
    }
    return out + "]";
}

Status parseRoot(const json::Value& root, CameraCalibration* out) {
    if (!root.isObject()) return invalid(root, "a calibration file must be a JSON object");
    Status st = checkKeys(root,
                          {"format", "version", "model", "camera_id", "image_size", "intrinsics",
                           "distortion", "plane", "rms_px", "description"},
                          "the calibration file");
    if (!st.ok()) return st;

    const json::Value* v = nullptr;
    st = require(root, "format", "the calibration file", &v);
    if (!st.ok()) return st;
    if (!v->isString() || v->asString() != kFormatName) {
        return invalid(*v, std::string("\"format\" must be \"") + kFormatName + "\"");
    }
    st = require(root, "version", "the calibration file", &v);
    if (!st.ok()) return st;
    if (!v->isInt() || v->asInt() != kFormatVersion) {
        return invalid(*v, "unsupported calibration format version (this build reads version 1)");
    }
    st = require(root, "model", "the calibration file", &v);
    if (!st.ok()) return st;
    if (!v->isString() || v->asString() != kModelPinhole) {
        return invalid(*v, "unsupported camera model (this build supports \"pinhole\")");
    }

    CameraCalibration c;
    if (const json::Value* id = root.find("camera_id")) {
        if (!id->isString()) return invalid(*id, "\"camera_id\" must be a string");
        c.camera_id = id->asString();
    }
    if (const json::Value* d = root.find("description")) {
        if (!d->isString()) return invalid(*d, "\"description\" must be a string");
        c.description = d->asString();
    }
    if (const json::Value* rms = root.find("rms_px")) {
        st = readFinite(*rms, "rms_px", &c.rms_px);
        if (!st.ok()) return st;
    }

    const json::Value* size = nullptr;
    st = requireObject(root, "image_size", "the calibration file", &size);
    if (!st.ok()) return st;
    st = checkKeys(*size, {"width", "height"}, "\"image_size\"");
    if (!st.ok()) return st;
    st = readSize(*size, "width", &c.image_width);
    if (!st.ok()) return st;
    st = readSize(*size, "height", &c.image_height);
    if (!st.ok()) return st;

    const json::Value* intr = nullptr;
    st = requireObject(root, "intrinsics", "the calibration file", &intr);
    if (!st.ok()) return st;
    st = checkKeys(*intr, {"fx", "fy", "cx", "cy"}, "\"intrinsics\"");
    if (!st.ok()) return st;
    const std::string intr_name = "\"intrinsics\"";
    st = readNumber(*intr, "fx", intr_name, &c.fx);
    if (!st.ok()) return st;
    st = readNumber(*intr, "fy", intr_name, &c.fy);
    if (!st.ok()) return st;
    st = readNumber(*intr, "cx", intr_name, &c.cx);
    if (!st.ok()) return st;
    st = readNumber(*intr, "cy", intr_name, &c.cy);
    if (!st.ok()) return st;
    if (!(c.fx > 0.0) || !(c.fy > 0.0)) return invalid(*intr, "\"fx\" and \"fy\" must be positive");

    st = readNumbers(root, "distortion", "the calibration file", &c.distortion);
    if (!st.ok()) return st;

    const json::Value* plane = nullptr;
    st = requireObject(root, "plane", "the calibration file", &plane);
    if (!st.ok()) return st;
    st = checkKeys(*plane, {"rotation", "translation_mm"}, "\"plane\"");
    if (!st.ok()) return st;
    st = readNumbers(*plane, "rotation", "\"plane\"", &c.rotation);
    if (!st.ok()) return st;
    st = readNumbers(*plane, "translation_mm", "\"plane\"", &c.translation);
    if (!st.ok()) return st;
    if (!isRotation(c)) {
        return invalid(*plane->find("rotation"),
                       "\"rotation\" must be an orthonormal matrix with determinant 1");
    }
    double s = 0.0;
    if (!intersectPlane(c, 0.0, 0.0, &s) || !(s > 0.0)) {
        return invalid(*plane,
                       "the measurement plane must be in front of the camera (the line of sight "
                       "through the principal point must hit it)");
    }
    *out = c;
    return Status::Ok();
}

}  // namespace

Status parseCalibration(const std::string& json_text, CameraCalibration* out) {
    if (out == nullptr) return {StatusCode::kInvalidArgument, "parseCalibration: out is null"};
    try {
        json::Value root;
        Status st = json::parse(json_text, &root);
        if (!st.ok()) return st;
        return parseRoot(root, out);
    } catch (const std::exception& e) {
        return {StatusCode::kInternal, std::string("failed to parse calibration: ") + e.what()};
    }
}

Status loadCalibrationFile(const std::string& utf8_path, CameraCalibration* out) {
    if (out == nullptr) return {StatusCode::kInvalidArgument, "loadCalibrationFile: out is null"};
    try {
        std::ifstream file(std::filesystem::u8path(utf8_path), std::ios::binary);
        if (!file) return {StatusCode::kNotFound, "cannot open calibration file " + utf8_path};
        const std::string text((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());
        Status st = parseCalibration(text, out);
        if (!st.ok()) return {st.code(), utf8_path + ": " + st.message()};
        return Status::Ok();
    } catch (const std::exception& e) {
        return {StatusCode::kInternal, utf8_path + ": " + e.what()};
    }
}

std::string calibrationToJson(const CameraCalibration& calib) {
    std::string out = "{\n";
    out += std::string("  \"format\": \"") + kFormatName + "\",\n";
    out += "  \"version\": " + std::to_string(kFormatVersion) + ",\n";
    out += std::string("  \"model\": \"") + kModelPinhole + "\",\n";
    if (!calib.camera_id.empty()) out += "  \"camera_id\": " + quote(calib.camera_id) + ",\n";
    out += "  \"image_size\": {\"width\": " + std::to_string(calib.image_width) +
           ", \"height\": " + std::to_string(calib.image_height) + "},\n";
    out += "  \"intrinsics\": {\"fx\": " + formatDouble(calib.fx) +
           ", \"fy\": " + formatDouble(calib.fy) + ", \"cx\": " + formatDouble(calib.cx) +
           ", \"cy\": " + formatDouble(calib.cy) + "},\n";
    out += "  \"distortion\": " + formatArray(calib.distortion) + ",\n";
    out += "  \"plane\": {\n";
    out += "    \"rotation\": " + formatArray(calib.rotation) + ",\n";
    out += "    \"translation_mm\": " + formatArray(calib.translation) + "\n";
    out += "  },\n";
    out += "  \"rms_px\": " + formatDouble(calib.rms_px);
    if (!calib.description.empty()) {
        out += ",\n  \"description\": " + quote(calib.description);
    }
    out += "\n}\n";
    return out;
}

bool pixelToPlane(const CameraCalibration& calib, const Point2D& pixel, Point2D* plane_mm) {
    if (plane_mm == nullptr || !(calib.fx > 0.0) || !(calib.fy > 0.0)) return false;
    const double xd = (pixel.x - calib.cx) / calib.fx;
    const double yd = (pixel.y - calib.cy) / calib.fy;
    double x = 0.0;
    double y = 0.0;
    if (!undistort(calib, xd, yd, &x, &y)) return false;
    double s = 0.0;
    if (!intersectPlane(calib, x, y, &s) || !(s > 0.0)) return false;
    // 交点在相机坐标系里是 s·(x, y, 1)；平面坐标 = Rᵀ·(交点 − t) 的前两个分量。
    const double px = s * x - calib.translation[0];
    const double py = s * y - calib.translation[1];
    const double pz = s - calib.translation[2];
    plane_mm->x = rot(calib, 0, 0) * px + rot(calib, 1, 0) * py + rot(calib, 2, 0) * pz;
    plane_mm->y = rot(calib, 0, 1) * px + rot(calib, 1, 1) * py + rot(calib, 2, 1) * pz;
    return true;
}

bool planeToPixel(const CameraCalibration& calib, const Point2D& plane_mm, Point2D* pixel) {
    if (pixel == nullptr) return false;
    // 相机坐标 = R·(x, y, 0) + t。
    const double X =
        rot(calib, 0, 0) * plane_mm.x + rot(calib, 0, 1) * plane_mm.y + calib.translation[0];
    const double Y =
        rot(calib, 1, 0) * plane_mm.x + rot(calib, 1, 1) * plane_mm.y + calib.translation[1];
    const double Z =
        rot(calib, 2, 0) * plane_mm.x + rot(calib, 2, 1) * plane_mm.y + calib.translation[2];
    if (!(Z > 0.0)) return false;
    double xd = 0.0;
    double yd = 0.0;
    distort(calib, X / Z, Y / Z, &xd, &yd);
    const double u = calib.fx * xd + calib.cx;
    const double v = calib.fy * yd + calib.cy;
    if (!std::isfinite(u) || !std::isfinite(v)) return false;
    pixel->x = u;
    pixel->y = v;
    return true;
}

}  // namespace oi
