// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "value_json.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <variant>

namespace oi {
namespace python {
namespace {

constexpr std::size_t kAlign = 64;
constexpr int kMaxSide = 1 << 20;  // 图最宽、最高多少像素，只用来挡住乱写的数
constexpr const char* kRegionKinds[] = {"rect", "rotated_rect", "polygon", "mask"};
constexpr const char* kVerdicts[] = {"unknown", "pass", "fail"};
constexpr const char* kDepths[] = {"u8", "u16", "f32"};

std::size_t rowBytes(const Image& image) {
    return static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.channels) *
           Image::bytesPerSample(image.depth);
}

// ---------------------------------------------------------------------------
// 写
// ---------------------------------------------------------------------------

Json number(double v) {
    if (std::isfinite(v)) return v;
    if (std::isnan(v)) return "nan";
    return v > 0 ? "inf" : "-inf";
}

Json point(const Point2D& p) { return Json::array({number(p.x), number(p.y)}); }

Json points(const std::vector<Point2D>& list) {
    Json::array_t flat;
    flat.reserve(2 * list.size());
    for (const Point2D& p : list) {
        flat.push_back(number(p.x));
        flat.push_back(number(p.y));
    }
    return flat;
}

struct Encoder {
    ImageWriter* images;

    Json operator()(const Region& r) const {
        return {{"kind", kRegionKinds[static_cast<int>(r.kind)]},
                {"cx", number(r.cx)},
                {"cy", number(r.cy)},
                {"width", number(r.width)},
                {"height", number(r.height)},
                {"angle_deg", number(r.angle_deg)},
                {"polygon", points(r.polygon)},
                {"mask", images->add(r.mask)}};
    }
    Json operator()(const Pose2D& p) const {
        return {{"x_px", number(p.x_px)},   {"y_px", number(p.y_px)},
                {"x_mm", number(p.x_mm)},   {"y_mm", number(p.y_mm)},
                {"scale", number(p.scale)}, {"has_physical", p.has_physical},
                {"score", number(p.score)}, {"angle_deg", number(p.angle_deg)}};
    }
    Json operator()(const Detection& d) const {
        Json contours = Json::array();
        for (const auto& contour : d.contours) contours.push_back(points(contour));
        return {{"class_id", d.class_id},
                {"class_name", d.class_name},
                {"confidence", number(static_cast<double>(d.confidence))},
                {"box", (*this)(d.box)},
                {"mask", images->add(d.mask)},
                {"mask_x", d.mask_x},
                {"mask_y", d.mask_y},
                {"contours", std::move(contours)},
                {"text", d.text}};
    }
    Json operator()(const Measurement& m) const {
        return {{"name", m.name},           {"value", number(m.value)},
                {"unit", m.unit},           {"lower", number(m.lower)},
                {"upper", number(m.upper)}, {"verdict", kVerdicts[static_cast<int>(m.verdict)]}};
    }
    Json operator()(const AnomalyResult& a) const {
        return {{"score", number(static_cast<double>(a.score))},
                {"heatmap", images->add(a.heatmap)}};
    }
    Json operator()(const Line2D& l) const {
        return {{"p1_px", point(l.p1_px)}, {"p2_px", point(l.p2_px)},
                {"p1_mm", point(l.p1_mm)}, {"p2_mm", point(l.p2_mm)},
                {"rms", number(l.rms)},    {"has_physical", l.has_physical},
                {"score", number(l.score)}};
    }
    Json operator()(const Circle2D& c) const {
        return {{"center_px", point(c.center_px)}, {"radius_px", number(c.radius_px)},
                {"center_mm", point(c.center_mm)}, {"radius_mm", number(c.radius_mm)},
                {"has_physical", c.has_physical},  {"rms", number(c.rms)},
                {"score", number(c.score)}};
    }
    template <typename T>
    Json operator()(const std::vector<T>& list) const {
        Json out = Json::array();
        for (const T& item : list) out.push_back((*this)(item));
        return out;
    }
    Json operator()(const Image& image) const { return images->add(image); }
    Json operator()(std::monostate) const { return nullptr; }
    Json operator()(bool v) const { return v; }
    Json operator()(std::int64_t v) const { return v; }
    Json operator()(double v) const { return number(v); }
    Json operator()(const std::string& v) const { return v; }
};

// ---------------------------------------------------------------------------
// 读。写得不对时抛异常（nlohmann/json 的或者 std::runtime_error），decodeValue 接住。
// ---------------------------------------------------------------------------

double toDouble(const Json& j) {
    if (j.is_number()) return j.get<double>();
    const auto& text = j.get_ref<const std::string&>();
    if (text == "nan") return std::numeric_limits<double>::quiet_NaN();
    if (text == "inf") return std::numeric_limits<double>::infinity();
    if (text == "-inf") return -std::numeric_limits<double>::infinity();
    throw std::runtime_error("bad number \"" + text + "\"");
}

float toFloat(const Json& j) { return static_cast<float>(toDouble(j)); }

Point2D toPoint(const Json& j) { return {toDouble(j.at(0)), toDouble(j.at(1))}; }

std::vector<Point2D> toPoints(const Json& j) {
    const auto& flat = j.get_ref<const Json::array_t&>();
    if (flat.size() % 2 != 0) throw std::runtime_error("odd number of coordinates");
    std::vector<Point2D> out;
    out.reserve(flat.size() / 2);
    for (std::size_t i = 0; i < flat.size(); i += 2) {
        out.push_back({toDouble(flat[i]), toDouble(flat[i + 1])});
    }
    return out;
}

template <std::size_t N>
int toEnum(const Json& j, const char* const (&names)[N]) {
    const auto& text = j.get_ref<const std::string&>();
    for (std::size_t i = 0; i < N; ++i) {
        if (text == names[i]) return static_cast<int>(i);
    }
    throw std::runtime_error("unknown name \"" + text + "\"");
}

struct Decoder {
    const std::uint8_t* memory;
    std::size_t size;

    void read(const Json& j, Image* out) const {
        *out = Image{};
        if (j.is_null()) return;
        const int width = j.at("width").get<int>();
        const int height = j.at("height").get<int>();
        const int channels = j.at("channels").get<int>();
        const auto depth = static_cast<PixelDepth>(toEnum(j.at("depth"), kDepths));
        const auto offset = j.at("offset").get<std::size_t>();
        if (width <= 0 || height <= 0 || width > kMaxSide || height > kMaxSide ||
            (channels != 1 && channels != 3 && channels != 4)) {
            throw std::runtime_error("bad image size");
        }
        const std::size_t bytes = static_cast<std::size_t>(width) *
                                  static_cast<std::size_t>(channels) *
                                  Image::bytesPerSample(depth) * static_cast<std::size_t>(height);
        if (offset > size || bytes > size - offset) {
            throw std::runtime_error("image is outside the shared memory");
        }
        *out = Image::allocate(width, height, channels, depth);
        std::memcpy(out->data.get(), memory + offset, bytes);
    }
    void read(const Json& j, Region* out) const {
        out->kind = static_cast<Region::Kind>(toEnum(j.at("kind"), kRegionKinds));
        out->cx = toDouble(j.at("cx"));
        out->cy = toDouble(j.at("cy"));
        out->width = toDouble(j.at("width"));
        out->height = toDouble(j.at("height"));
        out->angle_deg = toDouble(j.at("angle_deg"));
        out->polygon = toPoints(j.at("polygon"));
        read(j.at("mask"), &out->mask);
    }
    void read(const Json& j, Pose2D* out) const {
        out->x_px = toDouble(j.at("x_px"));
        out->y_px = toDouble(j.at("y_px"));
        out->x_mm = toDouble(j.at("x_mm"));
        out->y_mm = toDouble(j.at("y_mm"));
        out->has_physical = j.at("has_physical").get<bool>();
        out->angle_deg = toDouble(j.at("angle_deg"));
        out->scale = toDouble(j.at("scale"));
        out->score = toDouble(j.at("score"));
    }
    void read(const Json& j, Detection* out) const {
        out->class_id = j.at("class_id").get<int>();
        out->class_name = j.at("class_name").get<std::string>();
        out->confidence = toFloat(j.at("confidence"));
        read(j.at("box"), &out->box);
        read(j.at("mask"), &out->mask);
        out->mask_x = j.at("mask_x").get<int>();
        out->mask_y = j.at("mask_y").get<int>();
        for (const Json& contour : j.at("contours")) out->contours.push_back(toPoints(contour));
        out->text = j.at("text").get<std::string>();
    }
    void read(const Json& j, Measurement* out) const {
        out->name = j.at("name").get<std::string>();
        out->value = toDouble(j.at("value"));
        out->unit = j.at("unit").get<std::string>();
        out->lower = toDouble(j.at("lower"));
        out->upper = toDouble(j.at("upper"));
        out->verdict = static_cast<Verdict>(toEnum(j.at("verdict"), kVerdicts));
    }
    void read(const Json& j, AnomalyResult* out) const {
        out->score = toFloat(j.at("score"));
        read(j.at("heatmap"), &out->heatmap);
    }
    void read(const Json& j, Line2D* out) const {
        out->p1_px = toPoint(j.at("p1_px"));
        out->p2_px = toPoint(j.at("p2_px"));
        out->p1_mm = toPoint(j.at("p1_mm"));
        out->p2_mm = toPoint(j.at("p2_mm"));
        out->has_physical = j.at("has_physical").get<bool>();
        out->rms = toDouble(j.at("rms"));
        out->score = toDouble(j.at("score"));
    }
    void read(const Json& j, Circle2D* out) const {
        out->center_px = toPoint(j.at("center_px"));
        out->radius_px = toDouble(j.at("radius_px"));
        out->center_mm = toPoint(j.at("center_mm"));
        out->radius_mm = toDouble(j.at("radius_mm"));
        out->has_physical = j.at("has_physical").get<bool>();
        out->rms = toDouble(j.at("rms"));
        out->score = toDouble(j.at("score"));
    }
    template <typename T>
    void read(const Json& j, std::vector<T>* out) const {
        for (const Json& item : j.get_ref<const Json::array_t&>()) {
            out->emplace_back();
            read(item, &out->back());
        }
    }

    template <typename T>
    Value value(const Json& j) const {
        T out{};
        read(j, &out);
        return out;
    }
    Value value(const std::string& type, const Json& j) const {
        if (type == "bool") return j.get<bool>();
        if (type == "std::int64_t") return j.get<std::int64_t>();
        if (type == "double") return toDouble(j);
        if (type == "std::string") return j.get<std::string>();
        if (type == "Image") return value<Image>(j);
        if (type == "Region") return value<Region>(j);
        if (type == "Pose2D") return value<Pose2D>(j);
        if (type == "AnomalyResult") return value<AnomalyResult>(j);
        if (type == "std::vector<Pose2D>") return value<std::vector<Pose2D>>(j);
        if (type == "std::vector<Detection>") return value<std::vector<Detection>>(j);
        if (type == "std::vector<Measurement>") return value<std::vector<Measurement>>(j);
        if (type == "std::vector<Line2D>") return value<std::vector<Line2D>>(j);
        if (type == "std::vector<Circle2D>") return value<std::vector<Circle2D>>(j);
        throw std::runtime_error("unknown type " + type);
    }
};

}  // namespace

Json ImageWriter::add(const Image& image) {
    if (image.empty()) return nullptr;
    const std::size_t offset = (size_ + kAlign - 1) / kAlign * kAlign;
    images_.emplace_back(offset, &image);
    size_ = offset + rowBytes(image) * static_cast<std::size_t>(image.height);
    return {{"offset", offset},
            {"width", image.width},
            {"height", image.height},
            {"channels", image.channels},
            {"depth", kDepths[static_cast<int>(image.depth)]}};
}

void ImageWriter::write(std::uint8_t* memory) const {
    for (const auto& [offset, image] : images_) {
        const std::size_t row = rowBytes(*image);
        const auto height = static_cast<std::size_t>(image->height);
        if (image->stride == row) {
            std::memcpy(memory + offset, image->data.get(), row * height);
            continue;
        }
        for (std::size_t y = 0; y < height; ++y) {
            std::memcpy(memory + offset + y * row, image->data.get() + y * image->stride, row);
        }
    }
}

Json encodeValue(const Value& value, ImageWriter* images) {
    return std::visit(Encoder{images}, value);
}

Status decodeValue(const std::string& type, const Json& json, const std::uint8_t* memory,
                   std::size_t size, Value* out) {
    try {
        *out = Decoder{memory, size}.value(type, json);
        return Status::Ok();
    } catch (const std::exception& e) {
        return Status(StatusCode::kInternal,
                      std::string("bad value from the Python process: ") + e.what());
    }
}

}  // namespace python
}  // namespace oi
