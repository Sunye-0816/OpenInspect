// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "label_document.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <utility>

#include "config_files.h"
#include "dataset_store.h"
#include "utf8_text.h"

namespace oi {
namespace station {
namespace {

constexpr char kFormat[] = "openinspect.labels";
constexpr int kMaxImageSide = 100000;
constexpr double kEdgeTolerance = 1.0;  // 超出图边不到 1 个像素的裁到图内
constexpr std::size_t kMaxNameChars = 64;

Status invalid(const std::string& message) { return Status(StatusCode::kInvalidArgument, message); }

double roundCoordinate(double v) { return std::round(v * 100.0) / 100.0; }

// 坐标写成最短的十进制，如 812.5。不用 printf：它的小数点跟着系统的区域设置变。
void appendNumber(double v, std::string* out) {
    const long long cents = std::llround(v * 100.0);
    *out += std::to_string(cents / 100);
    const int rest = static_cast<int>(cents % 100);
    if (rest == 0) return;
    *out += '.';
    *out += static_cast<char>('0' + rest / 10);
    if (rest % 10 != 0) *out += static_cast<char>('0' + rest % 10);
}

template <typename Values>
void appendNumbers(const Values& values, std::string* out) {
    *out += '[';
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i > 0) *out += ',';
        appendNumber(values[i], out);
    }
    *out += ']';
}

bool readSide(const Json& j, const char* name, int* out) {
    if (!j.contains(name) || !j[name].is_number_integer()) return false;
    const auto v = j[name].get<long long>();
    if (v <= 0 || v > kMaxImageSide) return false;
    *out = static_cast<int>(v);
    return true;
}

bool readInt(const Json& j, const char* name, int* out) {
    if (!j.contains(name) || !j[name].is_number_integer()) return false;
    const auto v = j[name].get<long long>();
    if (v < 0 || v > 2000000000) return false;
    *out = static_cast<int>(v);
    return true;
}

// 一个坐标：是数、在图里（略微超出的裁掉），否则返回 false。
bool cleanCoordinate(const Json& j, int side, double* out) {
    if (!j.is_number()) return false;
    const double v = j.get<double>();
    if (!(v > -kEdgeTolerance && v < side + kEdgeTolerance)) return false;
    *out = roundCoordinate(std::min(std::max(v, 0.0), static_cast<double>(side)));
    return true;
}

// 目标的 polygons、box（COCO 里叫 segmentation、bbox）。
Status readShape(const Json* polygons, const Json* box, int width, int height, LabelObject* out) {
    std::size_t points = 0;
    double left = width, top = height, right = 0, bottom = 0;
    if (polygons != nullptr && !polygons->is_array()) return invalid("polygons must be an array");
    for (std::size_t i = 0; polygons != nullptr && i < polygons->size(); ++i) {
        const Json& flat = (*polygons)[i];
        if (!flat.is_array() || flat.size() < 6 || flat.size() % 2 != 0) {
            return invalid("a polygon needs at least 3 points given as x, y pairs");
        }
        points += flat.size() / 2;
        if (points > LabelDocument::kMaxPoints) return invalid("too many points");
        std::vector<double> polygon(flat.size());
        for (std::size_t k = 0; k < flat.size(); k += 2) {
            double& x = polygon[k];
            double& y = polygon[k + 1];
            if (!cleanCoordinate(flat[k], width, &x) || !cleanCoordinate(flat[k + 1], height, &y)) {
                return invalid("a polygon has a point outside the image");
            }
            left = std::min(left, x);
            right = std::max(right, x);
            top = std::min(top, y);
            bottom = std::max(bottom, y);
        }
        out->polygons.push_back(std::move(polygon));
    }
    if (out->polygons.empty()) {
        if (box == nullptr || !box->is_array() || box->size() != 4) {
            return invalid("box must be [left, top, width, height]");
        }
        for (const Json& v : *box) {
            if (!v.is_number()) return invalid("box must be [left, top, width, height]");
        }
        const double x = (*box)[0].get<double>(), y = (*box)[1].get<double>();
        if (!cleanCoordinate(x, width, &left) || !cleanCoordinate(y, height, &top) ||
            !cleanCoordinate(x + (*box)[2].get<double>(), width, &right) ||
            !cleanCoordinate(y + (*box)[3].get<double>(), height, &bottom)) {
            return invalid("the box is outside the image");
        }
    }
    if (right <= left || bottom <= top) return invalid("the object has no area");
    out->box = {left, top, roundCoordinate(right - left), roundCoordinate(bottom - top)};
    return Status::Ok();
}

const Json* findField(const Json& j, const char* name) {
    const auto it = j.find(name);
    return it == j.end() || it->is_null() ? nullptr : &*it;
}

// 去掉两头的空格，合规则时返回 true。
bool cleanClassName(const Json& j, std::string* out) {
    if (!j.is_string()) return false;
    std::string name = j.get<std::string>();
    const std::size_t begin = name.find_first_not_of(' ');
    if (begin == std::string::npos) return false;
    name = name.substr(begin, name.find_last_not_of(' ') - begin + 1);
    std::vector<char32_t> chars;
    if (!decodeUtf8(name, &chars) || chars.size() > kMaxNameChars) return false;
    if (std::any_of(chars.begin(), chars.end(), [](char32_t c) { return c < 0x20 || c == 0x7F; })) {
        return false;
    }
    *out = std::move(name);
    return true;
}

}  // namespace

const LabelDocument::Image* LabelDocument::find(const std::string& path) const {
    const auto it = images_.find(path);
    return it == images_.end() ? nullptr : &it->second;
}

void LabelDocument::set(const std::string& path, ImageLabels labels) {
    Image& image = images_[path];
    if (image.id == 0) image.id = next_image_id_++;
    image.labels = std::move(labels);
    image.text.clear();
    // 标注的编号由图的编号推出来，别的图变了它不变。一张图最多 kMaxObjects 个，不会重。
    long long id = static_cast<long long>(image.id) * 10000;
    for (const LabelObject& object : image.labels.objects) {
        std::string& t = image.text;
        if (!t.empty()) t += ",\n";
        t += "{\"id\":" + std::to_string(++id) + ",\"image_id\":" + std::to_string(image.id) +
             ",\"category_id\":" + std::to_string(object.class_id) + ",\"bbox\":";
        appendNumbers(object.box, &t);
        t += ",\"area\":";
        appendNumber(object.box[2] * object.box[3], &t);
        t += ",\"iscrowd\":0,\"segmentation\":[";
        for (std::size_t i = 0; i < object.polygons.size(); ++i) {
            if (i > 0) t += ',';
            appendNumbers(object.polygons[i], &t);
        }
        t += "]}";
    }
}

std::string LabelDocument::classesRevision() const {
    std::string text;
    for (const LabelClass& c : classes_) text += std::to_string(c.id) + " " + c.name + "\n";
    return contentRevision(text);
}

std::string LabelDocument::revision(const std::string& path) const {
    const Image* image = find(path);
    if (image == nullptr) return contentRevision("");
    return contentRevision(std::to_string(image->labels.width) + "x" +
                           std::to_string(image->labels.height) + "\n" + image->text);
}

Status LabelDocument::parseLabels(const Json& body, ImageLabels* out, int* bad_object) const {
    *bad_object = -1;
    ImageLabels labels;
    if (!body.is_object() || !readSide(body, "width", &labels.width) ||
        !readSide(body, "height", &labels.height) || !body.contains("objects") ||
        !body["objects"].is_array()) {
        return invalid("the body must be {\"width\", \"height\", \"objects\"}");
    }
    const Json& objects = body["objects"];
    if (objects.size() > kMaxObjects) return invalid("too many objects");
    for (std::size_t i = 0; i < objects.size(); ++i) {
        const Json& j = objects[i];
        *bad_object = static_cast<int>(i);
        LabelObject object;
        const auto known = [&](const LabelClass& c) { return c.id == object.class_id; };
        if (!j.is_object() || !readInt(j, "class_id", &object.class_id) ||
            std::none_of(classes_.begin(), classes_.end(), known)) {
            return invalid("unknown class_id");
        }
        const Status st = readShape(findField(j, "polygons"), findField(j, "box"), labels.width,
                                    labels.height, &object);
        if (!st.ok()) return st;
        labels.objects.push_back(std::move(object));
    }
    *bad_object = -1;
    *out = std::move(labels);
    return Status::Ok();
}

Status LabelDocument::replaceClasses(const Json& body, Json* changes, std::string* reason) {
    const auto bad = [&](const std::string& message) {
        *reason = "bad_class";
        return invalid(message);
    };
    if (!body.is_object() || !body.contains("classes") || !body["classes"].is_array()) {
        return bad("the body must be {\"classes\": [...]}");
    }
    if (body["classes"].size() > kMaxClasses) return bad("too many classes");
    std::map<int, std::string> old;
    for (const LabelClass& c : classes_) old[c.id] = c.name;
    std::vector<LabelClass> classes;
    std::set<std::string> names;
    std::map<int, std::string> removed = old;
    int next_id = next_class_id_;
    Json added = Json::array(), renamed = Json::array();
    for (const Json& j : body["classes"]) {
        LabelClass c;
        if (!j.is_object() || !j.contains("name") || !cleanClassName(j["name"], &c.name)) {
            return bad("a class name must have 1 to 64 characters");
        }
        if (!names.insert(c.name).second) return bad("duplicate class name: " + c.name);
        if (findField(j, "id") == nullptr) {
            c.id = next_id++;
            added.push_back(c.name);
        } else if (!readInt(j, "id", &c.id) || removed.erase(c.id) == 0) {
            return bad("unknown or repeated class id");
        } else if (old[c.id] != c.name) {
            renamed.push_back({{"from", old[c.id]}, {"to", c.name}});
        }
        classes.push_back(std::move(c));
    }

    const auto gone = [&](const LabelObject& o) { return removed.count(o.class_id) != 0; };
    std::size_t deleted = 0;
    for (const auto& entry : images_) {
        const auto& objects = entry.second.labels.objects;
        deleted += static_cast<std::size_t>(std::count_if(objects.begin(), objects.end(), gone));
    }
    if (deleted > 0 && !(body.contains("delete_objects") && body["delete_objects"] == true)) {
        *reason = "class_in_use";
        return Status(StatusCode::kFailedPrecondition,
                      std::to_string(deleted) + " object(s) still use a class that was removed");
    }
    for (auto& entry : images_) {
        ImageLabels labels = entry.second.labels;
        auto& objects = labels.objects;
        const auto first = std::remove_if(objects.begin(), objects.end(), gone);
        if (first == objects.end()) continue;
        objects.erase(first, objects.end());
        set(entry.first, std::move(labels));
    }
    classes_ = std::move(classes);
    next_class_id_ = next_id;
    Json removed_names = Json::array();
    for (const auto& entry : removed) removed_names.push_back(entry.second);
    *changes = {{"added", std::move(added)},
                {"renamed", std::move(renamed)},
                {"removed", std::move(removed_names)},
                {"deleted_objects", deleted}};
    return Status::Ok();
}

Json LabelDocument::classesJson() const {
    std::map<int, std::size_t> counts;
    for (const auto& entry : images_) {
        for (const LabelObject& object : entry.second.labels.objects) ++counts[object.class_id];
    }
    Json list = Json::array();
    for (const LabelClass& c : classes_) {
        list.push_back({{"id", c.id}, {"name", c.name}, {"objects", counts[c.id]}});
    }
    return list;
}

std::string LabelDocument::toCoco() const {
    Json info = {{"description", "Labels made with OpenInspect"},
                 {"format", kFormat},
                 {"version", 1},
                 {"next_class_id", next_class_id_},
                 {"next_image_id", next_image_id_}};
    // supercategory 写 none，rfdetr 才不会把没有上级的类别当成分组去掉。
    Json categories = Json::array();
    for (const LabelClass& c : classes_) {
        categories.push_back({{"id", c.id}, {"name", c.name}, {"supercategory", "none"}});
    }
    std::string images, annotations;
    std::size_t size = 0;
    for (const auto& entry : images_) size += entry.second.text.size() + 2;
    annotations.reserve(size);
    for (const auto& entry : images_) {
        const Image& image = entry.second;
        if (!images.empty()) images += ",\n";
        images += dumpJson({{"id", image.id},
                            {"file_name", entry.first},
                            {"width", image.labels.width},
                            {"height", image.labels.height}});
        if (image.text.empty()) continue;
        if (!annotations.empty()) annotations += ",\n";
        annotations += image.text;
    }
    return "{\"info\":" + dumpJson(info) + ",\n\"categories\":" + dumpJson(categories) +
           ",\n\"images\":[\n" + images + "\n],\n\"annotations\":[\n" + annotations + "\n]}\n";
}

Status LabelDocument::fromCoco(const std::string& text, LabelDocument* out, bool* own) {
    *own = false;
    const Json json = Json::parse(text, nullptr, false);
    if (!json.is_object()) return invalid("not a JSON object");
    for (const char* name : {"categories", "images", "annotations"}) {
        if (!json.contains(name) || !json[name].is_array()) {
            return invalid(std::string("no list of ") + name);
        }
    }
    const Json info = json.value("info", Json::object());
    *own = info.is_object() && info.contains("format") && info["format"] == kFormat;
    if (*own && (!info.contains("version") || info["version"] != 1)) {
        return invalid("the labels were saved by a newer version of the software");
    }

    LabelDocument doc;
    std::map<int, int> class_ids;  // 文件里的编号对应哪个类别；别的来源可能从 0 开始，重新编
    for (const Json& j : json["categories"]) {
        LabelClass c;
        int id = 0;
        if (!j.is_object() || !readInt(j, "id", &id) || !j.contains("name") ||
            !cleanClassName(j["name"], &c.name)) {
            return invalid("a category needs an id and a name");
        }
        c.id = *own ? id : doc.next_class_id_;
        doc.next_class_id_ = std::max(doc.next_class_id_, c.id + 1);
        if (!class_ids.emplace(id, c.id).second) return invalid("duplicate category id");
        doc.classes_.push_back(std::move(c));
    }
    std::map<int, std::pair<std::string, ImageLabels>> images;
    for (const Json& j : json["images"]) {
        int id = 0;
        ImageLabels labels;
        if (!j.is_object() || !readInt(j, "id", &id) || !j.contains("file_name") ||
            !j["file_name"].is_string() || !readSide(j, "width", &labels.width) ||
            !readSide(j, "height", &labels.height)) {
            return invalid("an image needs id, file_name, width and height");
        }
        const std::string path = j["file_name"].get<std::string>();
        if (!isDatasetImage("labeled", path)) return invalid("bad image path: " + path);
        if (!images.emplace(id, std::make_pair(path, std::move(labels))).second) {
            return invalid("duplicate image id");
        }
        if (*own) doc.next_image_id_ = std::max(doc.next_image_id_, id + 1);
    }
    for (const Json& j : json["annotations"]) {
        int image_id = 0, category_id = 0;
        if (!j.is_object() || !readInt(j, "image_id", &image_id) ||
            !readInt(j, "category_id", &category_id) || images.count(image_id) == 0 ||
            class_ids.count(category_id) == 0) {
            return invalid("an annotation refers to an unknown image or category");
        }
        ImageLabels& labels = images[image_id].second;
        LabelObject object;
        object.class_id = class_ids[category_id];
        const Status st = readShape(findField(j, "segmentation"), findField(j, "bbox"),
                                    labels.width, labels.height, &object);
        if (!st.ok()) return Status(st.code(), images[image_id].first + ": " + st.message());
        labels.objects.push_back(std::move(object));
    }
    for (auto& entry : images) {
        // 自己存的图保留原来的编号，这样没变过的标注重新存出来一个字不差，版本也不变。
        Image& image = doc.images_[entry.second.first];
        if (image.id != 0) return invalid("duplicate image: " + entry.second.first);
        image.id = *own ? entry.first : doc.next_image_id_++;
        doc.set(entry.second.first, std::move(entry.second.second));
    }
    if (*own) {
        int next = 0;
        if (readInt(info, "next_class_id", &next)) {
            doc.next_class_id_ = std::max(doc.next_class_id_, next);
        }
        if (readInt(info, "next_image_id", &next)) {
            doc.next_image_id_ = std::max(doc.next_image_id_, next);
        }
    }
    *out = std::move(doc);
    return Status::Ok();
}

Json objectsJson(const ImageLabels& labels) {
    Json list = Json::array();
    for (const LabelObject& object : labels.objects) {
        list.push_back(
            {{"class_id", object.class_id}, {"box", object.box}, {"polygons", object.polygons}});
    }
    return list;
}

}  // namespace station
}  // namespace oi
