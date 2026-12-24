// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一个数据集的标注（docs/api/service-api.md 3.23）的测试。退出码 = 失败的检查数。
// 1. 界面发来的目标：坐标、框、多边形、类别对不对，超出一点点的裁掉。
// 2. 改类别：新加、改名、删掉、还在用的。
// 3. 存成 COCO 再读回来；读检查数据集时写的统一格式；坏的文件。
// 4. 版本号：变了的才变。
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "label_document.h"
#include "run_test_support.h"

namespace {

using namespace station_test;
using oi::StatusCode;
using oi::station::ImageLabels;
using oi::station::LabelDocument;
using oi::station::objectsJson;

// nlohmann 的 {x} 里只有一个元素时，有的编译器当成 x 自己，有的当成数组，所以都走这几个函数。
Json boxObject(int class_id, const std::vector<double>& box) {
    return {{"class_id", class_id}, {"box", box}};
}

Json polygonObject(int class_id, const std::vector<std::vector<double>>& polygons) {
    return {{"class_id", class_id}, {"polygons", polygons}};
}

Json namedClass(const Json& id, const std::string& name) { return {{"id", id}, {"name", name}}; }

// 有“划痕”（1）、“压伤”（2）两个类别的。
LabelDocument twoClasses() {
    LabelDocument doc;
    Json changes;
    std::string reason;
    Json body;
    body["classes"] = {namedClass(nullptr, "划痕"), namedClass(nullptr, " 压伤 ")};
    body["classes"][1].erase("id");
    CHECK(doc.replaceClasses(body, &changes, &reason).ok());
    CHECK(changes["added"] == Json({"划痕", "压伤"}));
    return doc;
}

Json labelsBody(const Json& objects) {
    return {{"width", 200}, {"height", 100}, {"objects", objects}};
}

ImageLabels parse(const LabelDocument& doc, const Json& objects) {
    ImageLabels labels;
    int bad = 0;
    CHECK(doc.parseLabels(labelsBody(objects), &labels, &bad).ok());
    CHECK(bad == -1);
    return labels;
}

void testParse() {
    const LabelDocument doc = twoClasses();
    CHECK(parse(doc, Json::array()).objects.empty());

    // 有多边形时框照它算，没有时用给的框；坐标留两位小数，超出不到 1 个像素的裁掉。
    Json objects = {polygonObject(1, {{10.123, 20, 50, 20.5, 199.99, 100.4}}),
                    boxObject(2, {-0.5, 10, 30.25, 40}), boxObject(2, {1, 2, 3, 4})};
    objects[1]["polygons"] = Json::array();
    objects[2]["polygons"] = nullptr;
    objects[2]["score"] = 0.5;
    const Json out = objectsJson(parse(doc, objects));
    CHECK(out[0]["class_id"] == 1 && out[0]["box"] == Json({10.12, 20.0, 189.87, 80.0}));
    CHECK(out[0]["polygons"].size() == 1);
    CHECK(out[0]["polygons"][0] == Json({10.12, 20.0, 50.0, 20.5, 199.99, 100.0}));
    CHECK(out[1]["box"] == Json({0.0, 10.0, 29.75, 40.0}));
    CHECK(out[2]["box"] == Json({1.0, 2.0, 3.0, 4.0}));

    // 第二个目标不对。
    const Json good = objects[0];
    Json text_id = good, no_shape = good, text_box = boxObject(1, {}), not_polygons = good;
    text_id["class_id"] = "1";
    no_shape.erase("polygons");
    text_box["box"] = {1, 1, "5", 5};
    not_polygons["polygons"] = 3;
    for (const Json& bad_object :
         {Json(5), text_id, no_shape, text_box, not_polygons, boxObject(3, {1, 1, 5, 5}),
          boxObject(1, {1, 1, 5}), boxObject(1, {1, 1, 0, 5}), boxObject(1, {5, 5, -3, 5}),
          boxObject(1, {190, 1, 11, 5}), boxObject(1, {-1, 1, 11, 5}),
          polygonObject(1, {{1, 1, 5, 5}}), polygonObject(1, {{1, 1, 5, 5, 9}}),
          polygonObject(1, {{1, 1, 5, 5, 9, 101}}), polygonObject(1, {{1, 1, 5, 1, 9, 1}})}) {
        ImageLabels labels;
        int bad = -1;
        const auto st = doc.parseLabels(labelsBody({good, bad_object}), &labels, &bad);
        CHECK(st.code() == StatusCode::kInvalidArgument && bad == 1 && labels.objects.empty());
    }

    // 不是哪个目标的问题。
    Json too_many = Json::array();
    for (std::size_t i = 0; i <= LabelDocument::kMaxObjects; ++i) too_many.push_back(good);
    Json no_size = labelsBody(Json::array()), zero = no_size, fraction = no_size;
    no_size.erase("width");
    zero["height"] = 0;
    fraction["width"] = 10.5;
    for (const Json& body : {Json(), Json::object(), labelsBody(nullptr), labelsBody(too_many),
                             no_size, zero, fraction}) {
        ImageLabels labels;
        int bad = 7;
        CHECK(!doc.parseLabels(body, &labels, &bad).ok() && bad == -1);
    }
    std::vector<double> points;
    for (std::size_t i = 0; i <= LabelDocument::kMaxPoints; ++i) {
        points.push_back(static_cast<double>(i % 200));
        points.push_back(static_cast<double>(i % 100));
    }
    ImageLabels labels;
    int bad = -1;
    const Json many_points = Json::array({polygonObject(1, {points})});
    CHECK(!doc.parseLabels(labelsBody(many_points), &labels, &bad).ok() && bad == 0);
}

void testClasses() {
    LabelDocument doc = twoClasses();
    CHECK(doc.classesJson() == Json({{{"id", 1}, {"name", "划痕"}, {"objects", 0}},
                                     {{"id", 2}, {"name", "压伤"}, {"objects", 0}}}));
    doc.set("a.png", parse(doc, {boxObject(1, {1, 1, 5, 5}), boxObject(2, {1, 1, 5, 5}),
                                 boxObject(2, {2, 2, 5, 5})}));
    doc.set("b.png", parse(doc, Json::array({boxObject(1, {1, 1, 5, 5})})));
    const std::string a = doc.revision("a.png"), b = doc.revision("b.png");
    const std::string before = doc.classesRevision();

    Json changes;
    std::string reason;
    const auto replace = [&](const Json& classes, bool delete_objects = false) {
        reason.clear();
        const Json body = {{"classes", classes}, {"delete_objects", delete_objects}};
        return doc.replaceClasses(body, &changes, &reason);
    };
    const Json one = namedClass(1, "划痕"), two = namedClass(2, "压伤");
    std::string long_name;
    for (int i = 0; i < 64; ++i) long_name += "长";
    CHECK(replace({one, two, namedClass(nullptr, long_name)}).ok());
    CHECK(replace({one, two}).ok());  // 3 用过了，不再用
    Json too_many = Json::array();
    for (std::size_t i = 0; i <= LabelDocument::kMaxClasses; ++i) {
        too_many.push_back({{"name", "c" + std::to_string(i)}});
    }
    for (const Json& classes :
         {Json(), Json({one, one}), Json({one, namedClass(9, "x")}),
          Json({one, two, namedClass(nullptr, "划痕 ")}), Json({namedClass(1, "  "), two}),
          Json({one, two, namedClass(nullptr, long_name + "长")}),
          Json({one, two, namedClass(nullptr, "a\nb")}), Json({one, two, 5}), too_many}) {
        CHECK(replace(classes).code() == StatusCode::kInvalidArgument && reason == "bad_class");
    }
    CHECK(replace(Json::array({one})).code() == StatusCode::kFailedPrecondition &&
          reason == "class_in_use");
    CHECK(doc.classesRevision() == before);

    // 改名、换顺序，标注不变。
    CHECK(replace({two, namedClass(1, "划伤"), namedClass(nullptr, "缺料")}).ok());
    CHECK(changes["renamed"].size() == 1 && changes["renamed"][0]["from"] == "划痕");
    CHECK(changes["renamed"][0]["to"] == "划伤" && changes["removed"].empty());
    CHECK(changes["added"] == Json::array({"缺料"}));
    CHECK(doc.classesRevision() != before && doc.revision("a.png") == a);
    CHECK(doc.classesJson() == Json({{{"id", 2}, {"name", "压伤"}, {"objects", 2}},
                                     {{"id", 1}, {"name", "划伤"}, {"objects", 2}},
                                     {{"id", 4}, {"name", "缺料"}, {"objects", 0}}}));

    // 连目标一起删：只有用到它的图变了，还算标好了。
    CHECK(replace(Json::array({namedClass(1, "划伤")}), true).ok());
    CHECK(changes["deleted_objects"] == 2 && changes["removed"] == Json({"压伤", "缺料"}));
    CHECK(doc.find("a.png")->labels.objects.size() == 1);
    CHECK(doc.revision("a.png") != a && doc.revision("b.png") == b);
}

void testRoundTrip() {
    LabelDocument doc = twoClasses();
    doc.set("图片/b.jpg",
            parse(doc, {polygonObject(2, {{1, 2, 30.05, 4, 5, 60.5}, {1, 1, 2, 1, 2, 3}}),
                        boxObject(1, {0.33, 0.67, 99.99, 50})}));
    doc.set("a.jpg", parse(doc, Json::array()));
    doc.set("c.jpg", parse(doc, Json::array()));
    doc.clear("c.jpg");
    const std::string text = doc.toCoco();
    const Json coco = Json::parse(text);
    CHECK(coco["categories"].size() == 2 && coco["categories"][1]["name"] == "压伤");
    CHECK(coco["images"].size() == 2 && coco["images"][0]["file_name"] == "a.jpg");
    CHECK(coco["annotations"].size() == 2);
    const Json& first = coco["annotations"][0];
    CHECK(first["image_id"] == coco["images"][1]["id"] && first["category_id"] == 2);
    CHECK(first["bbox"] == Json({1, 1, 29.05, 59.5}) && first["iscrowd"] == 0);
    CHECK(first["segmentation"].size() == 2 && first["id"] != coco["annotations"][1]["id"]);

    // 读回来再存，一个字不差，版本也不变。
    LabelDocument back;
    bool own = false;
    CHECK(LabelDocument::fromCoco(text, &back, &own).ok() && own);
    CHECK(back.toCoco() == text);
    CHECK(back.classesRevision() == doc.classesRevision());
    CHECK(back.revision("图片/b.jpg") == doc.revision("图片/b.jpg"));

    // 没标过的图版本都一样，标成良品图就变了。
    CHECK(back.find("c.jpg") == nullptr && back.revision("c.jpg") == back.revision("d.jpg"));
    CHECK(back.revision("a.jpg") != back.revision("c.jpg"));

    LabelDocument empty;
    CHECK(LabelDocument::fromCoco(LabelDocument().toCoco(), &empty, &own).ok() && own);
    CHECK(empty.classes().empty() && empty.images().empty());
}

void testImport() {
    // 检查数据集时写的：类别从 0 编号，多边形和框都有。
    Json coco = Json::parse(R"({
      "images": [{"id": 0, "file_name": "images/1.jpg", "width": 100, "height": 50},
                 {"id": 1, "file_name": "images/2.jpg", "width": 100, "height": 50}],
      "annotations": [{"id": 1, "image_id": 1, "category_id": 1, "bbox": [10.000001, 5, 20, 20]},
                      {"id": 2, "image_id": 1, "category_id": 0, "bbox": [0, 0, 1, 1],
                       "segmentation": [[1, 1, 9, 1, 9, 9]]}],
      "categories": [{"id": 0, "name": "孔"}, {"id": 1, "name": "划痕"}]})");
    LabelDocument doc;
    bool own = true;
    CHECK(LabelDocument::fromCoco(coco.dump(), &doc, &own).ok() && !own);
    CHECK(doc.classesJson() == Json({{{"id", 1}, {"name", "孔"}, {"objects", 1}},
                                     {{"id", 2}, {"name", "划痕"}, {"objects", 1}}}));
    CHECK(doc.find("images/1.jpg")->labels.objects.empty());
    const Json objects = objectsJson(doc.find("images/2.jpg")->labels);
    CHECK(objects[0]["class_id"] == 2 && objects[0]["box"] == Json({10.0, 5.0, 20.0, 20.0}));
    CHECK(objects[1]["class_id"] == 1 && objects[1]["box"] == Json({1.0, 1.0, 8.0, 8.0}));

    // 坏的：每次改坏一处。
    const auto rejects = [&](const std::string& pointer, const Json& value) {
        // 一级一级往下找：直接用 json_pointer 取值，在苹果的 libc++ 上会碰到 json.hpp
        // 里已弃用的比较函数，编不过。
        Json bad = coco;
        Json* at = &bad;
        std::istringstream keys(pointer.substr(1));
        for (std::string key; std::getline(keys, key, '/');) {
            if (at->is_array()) {
                const std::size_t index = std::stoul(key);
                at = &at->at(index);
            } else {
                at = &at->at(key);
            }
        }
        *at = value;
        LabelDocument out;
        return !LabelDocument::fromCoco(bad.dump(), &out, &own).ok() && out.images().empty();
    };
    CHECK(rejects("/images", nullptr) && rejects("/images/0/id", 1));
    CHECK(rejects("/images/0/file_name", "../1.jpg") && rejects("/images/0/file_name", "1.txt"));
    CHECK(rejects("/images/0/file_name", "images/2.jpg") && rejects("/images/0/width", 0));
    CHECK(rejects("/categories/0/id", 1) && rejects("/categories/0/name", ""));
    CHECK(rejects("/annotations/0/image_id", 7) && rejects("/annotations/0/category_id", 7));
    CHECK(rejects("/annotations/0/bbox/0", 99) && rejects("/annotations/0/bbox", nullptr));
    LabelDocument out;
    CHECK(!LabelDocument::fromCoco("{", &out, &own).ok() && !own);
    CHECK(!LabelDocument::fromCoco("[]", &out, &own).ok());
    // 更新的版本存的，不认识，不能当成别的软件的。
    Json newer = Json::parse(twoClasses().toCoco());
    newer["info"]["version"] = 2;
    CHECK(!LabelDocument::fromCoco(newer.dump(), &out, &own).ok() && own);
}

}  // namespace

int main() {
    RUN_TEST(testParse);
    RUN_TEST(testClasses);
    RUN_TEST(testRoundTrip);
    RUN_TEST(testImport);
    if (g_failures.load() == 0) std::cout << "all oi_station label document tests passed\n";
    return g_failures.load();
}
