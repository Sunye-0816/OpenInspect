// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "output_json.h"

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <variant>

#include "oi/flow.h"

namespace oi {
namespace station {
namespace {

// JSON 没有 NaN 和无穷大，写成 null。
Json number(double v) { return std::isfinite(v) ? Json(v) : Json(nullptr); }

Json point(const Point2D& p) {
    Json j;
    j["x"] = number(p.x);
    j["y"] = number(p.y);
    return j;
}

const char* verdictName(Verdict v) {
    switch (v) {
        case Verdict::kPass:
            return "pass";
        case Verdict::kFail:
            return "fail";
        case Verdict::kUnknown:
            break;
    }
    return "unknown";
}

// 掩膜、热力图：空的写 null，否则只写尺寸。
Json optionalImage(const Image& image) {
    return image.empty() ? Json(nullptr) : imageSizeJson(image);
}

Json regionJson(const Region& r) {
    Json j;
    switch (r.kind) {
        case Region::Kind::kRect:
        case Region::Kind::kRotatedRect:
            j["kind"] = r.kind == Region::Kind::kRect ? "rect" : "rotated_rect";
            j["cx"] = number(r.cx);
            j["cy"] = number(r.cy);
            j["width"] = number(r.width);
            j["height"] = number(r.height);
            // 正矩形没有旋转。
            j["angle_deg"] = r.kind == Region::Kind::kRect ? Json(0.0) : number(r.angle_deg);
            break;
        case Region::Kind::kPolygon:
            j["kind"] = "polygon";
            j["points"] = Json::array();
            for (const auto& p : r.polygon) j["points"].push_back(point(p));
            break;
        case Region::Kind::kMask:
            j["kind"] = "mask";
            j["mask"] = imageSizeJson(r.mask);
            break;
    }
    return j;
}

Json poseJson(const Pose2D& p) {
    Json j;
    j["x_px"] = number(p.x_px);
    j["y_px"] = number(p.y_px);
    j["angle_deg"] = number(p.angle_deg);
    j["scale"] = number(p.scale);
    j["score"] = number(p.score);
    j["has_physical"] = p.has_physical;
    j["x_mm"] = p.has_physical ? number(p.x_mm) : Json(nullptr);
    j["y_mm"] = p.has_physical ? number(p.y_mm) : Json(nullptr);
    return j;
}

// 按十分之一像素取整，整像素不用浮点写法，减小每件记录的体积。
Json coordinate(double value) {
    const double v = std::round(value * 10) / 10;
    if (v >= std::numeric_limits<int>::min() && v <= std::numeric_limits<int>::max() &&
        v == std::trunc(v))
        return static_cast<int>(v);
    return number(v);
}

Json detectionJson(const Detection& d) {
    Json j;
    j["class_id"] = d.class_id;
    j["class_name"] = d.class_name;
    j["confidence"] = number(static_cast<double>(d.confidence));
    j["box"] = regionJson(d.box);
    Json mask = nullptr;
    if (!d.mask.empty()) {
        mask["x"] = d.mask_x;
        mask["y"] = d.mask_y;
        mask.update(imageSizeJson(d.mask));
    }
    j["mask"] = std::move(mask);
    auto& contours = j["contours"] = Json::array();
    for (const auto& ring : d.contours) {
        Json::array_t coords;
        coords.reserve(2 * ring.size());
        for (const auto& p : ring) {
            coords.push_back(coordinate(p.x));
            coords.push_back(coordinate(p.y));
        }
        contours.push_back(std::move(coords));
    }
    // 只有读码、OCR 有：别的检测不写，运行记录不变大。
    if (!d.text.empty()) j["text"] = d.text;
    return j;
}

Json measurementJson(const Measurement& m) {
    Json j;
    j["name"] = m.name;
    j["value"] = number(m.value);
    j["unit"] = m.unit;
    j["lower"] = number(m.lower);
    j["upper"] = number(m.upper);
    j["verdict"] = verdictName(m.verdict);
    return j;
}

Json anomalyJson(const AnomalyResult& a) {
    Json j;
    j["score"] = number(static_cast<double>(a.score));
    j["heatmap"] = optionalImage(a.heatmap);
    return j;
}

Json lineJson(const Line2D& l) {
    Json j;
    j["p1_px"] = point(l.p1_px);
    j["p2_px"] = point(l.p2_px);
    j["has_physical"] = l.has_physical;
    j["p1_mm"] = l.has_physical ? point(l.p1_mm) : Json(nullptr);
    j["p2_mm"] = l.has_physical ? point(l.p2_mm) : Json(nullptr);
    j["rms"] = number(l.rms);
    j["score"] = number(l.score);
    return j;
}

Json circleJson(const Circle2D& c) {
    Json j;
    j["center_px"] = point(c.center_px);
    j["radius_px"] = number(c.radius_px);
    j["has_physical"] = c.has_physical;
    j["center_mm"] = c.has_physical ? point(c.center_mm) : Json(nullptr);
    j["radius_mm"] = c.has_physical ? number(c.radius_mm) : Json(nullptr);
    j["rms"] = number(c.rms);
    j["score"] = number(c.score);
    return j;
}

template <typename T, typename Fn>
Json arrayOf(const std::vector<T>& items, Fn fn) {
    Json j = Json::array();
    for (const auto& item : items) j.push_back(fn(item));
    return j;
}

struct ValueVisitor {
    Json operator()(const std::monostate&) const { return nullptr; }
    Json operator()(bool v) const { return v; }
    Json operator()(std::int64_t v) const { return v; }
    Json operator()(double v) const { return number(v); }
    Json operator()(const std::string& v) const { return v; }
    Json operator()(const Image& v) const { return imageSizeJson(v); }
    Json operator()(const Region& v) const { return regionJson(v); }
    Json operator()(const Pose2D& v) const { return poseJson(v); }
    Json operator()(const std::vector<Pose2D>& v) const { return arrayOf(v, poseJson); }
    Json operator()(const std::vector<Detection>& v) const { return arrayOf(v, detectionJson); }
    Json operator()(const std::vector<Measurement>& v) const { return arrayOf(v, measurementJson); }
    Json operator()(const AnomalyResult& v) const { return anomalyJson(v); }
    Json operator()(const std::vector<Line2D>& v) const { return arrayOf(v, lineJson); }
    Json operator()(const std::vector<Circle2D>& v) const { return arrayOf(v, circleJson); }
};

}  // namespace

const char* depthName(PixelDepth depth) {
    switch (depth) {
        case PixelDepth::kU8:
            return "u8";
        case PixelDepth::kU16:
            return "u16";
        case PixelDepth::kF32:
            return "f32";
    }
    return "u8";
}

Json imageSizeJson(const Image& image) {
    Json j;
    j["width"] = image.width;
    j["height"] = image.height;
    j["channels"] = image.channels;
    j["depth"] = depthName(image.depth);
    return j;
}

Json measurementsJson(const std::vector<Measurement>& measurements) {
    return arrayOf(measurements, measurementJson);
}

Json pieceMessage(const std::string& device, const Json& record, const Json& fields,
                  Json measurements, Json texts) {
    Json j;
    j["device"] = device;
    if (!record.is_null()) j["record"] = record;
    for (const char* key : {"time", "station", "part_id", "seq", "outcome", "error"})
        j[key] = fields.at(key);
    j["measurements"] = std::move(measurements);
    j["texts"] = std::move(texts);
    return j;
}

Json textJson(const std::string& name, const Json& value) {
    Json j;
    j["name"] = name;
    j["value"] = value;
    return j;
}

Json outputToJson(const Value& value) {
    Json j;
    j["type"] = valueTypeName(value);
    j["value"] = std::visit(ValueVisitor{}, value);
    return j;
}

Json outputsToJson(const std::vector<std::pair<std::string, Value>>& outputs,
                   const OutputInputs* sources) {
    Json j = Json::object();
    for (const auto& output : outputs) {
        auto& value = j[output.first];
        value = outputToJson(output.second);
        if (sources) {
            auto it = sources->find(output.first);
            value["input"] =
                it == sources->end() || it->second.empty() ? Json(nullptr) : Json(it->second);
        }
    }
    return j;
}

}  // namespace station
}  // namespace oi
