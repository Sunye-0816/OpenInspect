// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 在界面里标注（docs/api/service-api.md 3.23）的测试。退出码 = 失败的检查数。
// 1. 只有图片的数据集：标、清掉、改类别，重新打开以后还在；图不见了；别的程序改了文件。
// 2. 传上来的标注：没检查过不给标，第一次存时转成一份，原来的留着；存到一半断了接着做。
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "dataset_store.h"
#include "label_store.h"
#include "run_test_support.h"

namespace {

using namespace station_test;
using oi::StatusCode;
using oi::station::DatasetInfo;
using oi::station::DatasetStore;
using oi::station::LabelStore;

Json boxObject(int class_id, const std::vector<double>& box) {
    return {{"class_id", class_id}, {"box", box}};
}

Json labelsBody(const std::vector<Json>& objects) {
    return {{"width", 100}, {"height", 80}, {"objects", objects}};
}

Json classesBody(const std::vector<Json>& classes) {
    Json body;
    body["classes"] = classes;
    return body;
}

Json newClass(const std::string& name) { return {{"id", nullptr}, {"name", name}}; }

// 一个数据集，和标注它的几个操作；每个操作都检查返回的 reason。
struct Labeler {
    std::shared_ptr<DatasetStore> datasets;
    LabelStore store;
    std::string name;

    Labeler(const fs::path& root, std::string dataset)
        : datasets(std::make_shared<DatasetStore>(root.u8string())),
          store(datasets),
          name(std::move(dataset)) {}

    Json images(const std::string& expected = "") {
        Json out;
        std::string reason;
        CHECK(store.images(name, &out, &reason).ok() == expected.empty() && reason == expected);
        return out;
    }
    Json labels(const std::string& path, const std::string& expected = "") {
        Json out;
        std::string reason;
        const auto st = store.labels(name, path, &out, &reason);
        CHECK(st.ok() == expected.empty() && reason == expected);
        return out;
    }
    void put(const std::string& path, const std::vector<Json>& objects,
             const std::string& expected = "") {
        const Json now = labels(path);
        Json out;
        int bad = 0;
        std::string reason;
        const auto st = store.putLabels(name, path, now.value("revision", ""), labelsBody(objects),
                                        &out, &bad, &reason);
        CHECK(st.ok() == expected.empty() && reason == expected);
        if (st.ok()) CHECK(out["revision"] == labels(path)["revision"]);
    }
    void clear(const std::string& path) {
        std::string reason;
        CHECK(store.clearLabels(name, path, &reason).ok());
    }
    Json putClasses(const std::vector<Json>& classes) {
        Json out, changes;
        std::string reason;
        CHECK(store
                  .putClasses(name, images()["revision"].get<std::string>(), classesBody(classes),
                              &out, &changes, &reason)
                  .ok());
        return out["classes"];
    }
    // 每张图一项，如 "a.png labeled 2"。
    std::vector<std::string> states() {
        std::vector<std::string> list;
        const Json all = images();
        for (const Json& j : all["images"]) {
            list.push_back(j["path"].get<std::string>() + " " + j["state"].get<std::string>() +
                           " " + std::to_string(j["objects"].get<int>()));
        }
        return list;
    }
};

using Strings = std::vector<std::string>;

void createDataset(DatasetStore& store, const std::string& name, const std::string& kind) {
    DatasetInfo info;
    std::string reason;
    CHECK(store.create(name, kind, &info, &reason).ok() && !info.labeled_here);
}

void testFreshDataset() {
    TempDir dir;
    Labeler part(dir.path, "零件A");
    part.images("dataset_not_found");
    createDataset(*part.datasets, "零件A", "labeled");
    createDataset(*part.datasets, "良品", "good_defect");
    const fs::path root = dir.path / fs::u8path("零件A");
    CHECK(part.images()["images"].empty() && part.images()["classes"].empty());
    for (const char* path : {"files/images/1.png", "files/images/图 2.jpg", "files/3.bmp"}) {
        fs::create_directories((root / fs::u8path(path)).parent_path());
        writeFile(root / fs::u8path(path), "x");
    }
    // LabelImg 自带的类别表不算标注，第一次存的时候挪走。
    writeFile(root / "files" / "images" / "classes.txt", "dog\n");
    CHECK(part.states() == Strings({"3.bmp unlabeled 0", "images/1.png unlabeled 0",
                                    "images/图 2.jpg unlabeled 0"}));
    Json j = part.labels("images/1.png");
    CHECK(j["state"] == "unlabeled" && j["width"].is_null() && j["objects"].empty());

    j = part.putClasses({newClass("划痕"), newClass("压伤")});
    CHECK(j.size() == 2 && j[1]["id"] == 2 && j[1]["name"] == "压伤");
    part.put("images/图 2.jpg", {boxObject(1, {1, 2, 3, 4}), boxObject(2, {5, 6, 7, 8})});
    part.put("3.bmp", {});
    part.put("images/1.png", {boxObject(3, {1, 2, 3, 4})}, "bad_labels");
    const Strings marked = {"3.bmp labeled 0", "images/1.png unlabeled 0",
                            "images/图 2.jpg labeled 2"};
    CHECK(part.states() == marked);
    j = part.labels("images/图 2.jpg");
    CHECK(j["path"] == "images/图 2.jpg" && j["width"] == 100 && j["height"] == 80);
    CHECK(j["objects"][1]["box"] == Json({5.0, 6.0, 7.0, 8.0}));
    CHECK(j["objects"][1]["score"].is_null() && j["objects"][1]["polygons"].empty());
    CHECK(fs::exists(root / "original-labels" / "images" / "classes.txt") &&
          !fs::exists(root / "files" / "images" / "classes.txt"));

    // 重新打开还在，类别的编号不重用。
    Labeler again(dir.path, "零件A");
    CHECK(again.states() == marked);
    CHECK(again.labels("images/图 2.jpg") == j);
    again.putClasses(
        {{{"id", 1}, {"name", "划伤"}}, {{"id", 2}, {"name", "压伤"}}, newClass("孔")});
    j = again.putClasses({{{"id", 1}, {"name", "划伤"}}, {{"id", 2}, {"name", "压伤"}}});
    j = Labeler(dir.path, "零件A").putClasses({j[0], j[1], newClass("缺料")});
    CHECK(j[2]["id"] == 4 && j[0]["objects"] == 1);

    // part 记着的是旧的：文件变了就重新读。
    CHECK(part.images()["classes"] == j);

    // 界面里标过以后只能再放图片。
    DatasetInfo info;
    std::string reason;
    CHECK(part.datasets->find("零件A", &info) && info.labeled_here && info.file_count == 4);
    CHECK(oi::station::datasetJson(info, false)["labeled_here"] == true);
    for (const char* path : {"labels/1.txt", "annotations.json"}) {
        CHECK(part.datasets->putFile("零件A", path, "x", &reason).code() ==
                  StatusCode::kFailedPrecondition &&
              reason == "labeled_here");
    }
    CHECK(part.datasets->putFile("零件A", "images/4.png", "x", &reason).ok());

    // 图不见了：列出来，能去掉它的标注；没标过的清了也没事。
    fs::remove(root / "files" / "3.bmp");
    part.labels("3.bmp", "file_not_found");
    CHECK(part.states() == Strings({"3.bmp missing 0", "images/1.png unlabeled 0",
                                    "images/4.png unlabeled 0", "images/图 2.jpg labeled 2"}));
    part.clear("3.bmp");
    part.clear("images/图 2.jpg");
    part.clear("images/1.png");
    part.clear("../dataset.json");
    CHECK(part.states() == Strings({"images/1.png unlabeled 0", "images/4.png unlabeled 0",
                                    "images/图 2.jpg unlabeled 0"}));
    for (const char* path : {"../dataset.json", "", "images", "images/5.png", "annotations.json"}) {
        part.labels(path, "file_not_found");
    }

    part.name = "良品";
    part.images("dataset_mismatch");
}

void testImportedLabels() {
    TempDir dir;
    Labeler part(dir.path, "yolo");
    createDataset(*part.datasets, "yolo", "labeled");
    const fs::path root = dir.path / "yolo";
    fs::create_directories(root / "files" / "images");
    fs::create_directories(root / "files" / "labels");
    writeFile(root / "files" / "images" / "1.png", "x");
    writeFile(root / "files" / "images" / "2.png", "x");
    writeFile(root / "files" / "labels" / "1.txt", "0 0.5 0.5 0.1 0.1");
    writeFile(root / "files" / "classes.txt", "hole");
    part.images("dataset_not_ready");

    // 检查通过：训练程序写了一份 COCO。
    const auto check = [&](bool ok) {
        const fs::path coco = dir.path / ".tmp-coco";
        fs::create_directories(coco);
        writeFile(coco / "annotations.json", R"({
          "images": [{"id": 0, "file_name": "images/1.png", "width": 100, "height": 80}],
          "annotations": [{"id": 1, "image_id": 0, "category_id": 0, "bbox": [45, 36, 10, 8]}],
          "categories": [{"id": 0, "name": "hole"}]})");
        DatasetInfo info;
        CHECK(part.datasets->find("yolo", &info));
        CHECK(
            part.datasets
                ->saveCheck("yolo", info.fingerprint, ok, Json::object(), ok ? coco.u8string() : "")
                .ok());
    };
    check(false);
    part.images("dataset_not_ready");
    check(true);
    CHECK(part.states() == Strings({"images/1.png labeled 1", "images/2.png unlabeled 0"}));
    CHECK(part.images()["classes"][0]["name"] == "hole");
    DatasetInfo info;
    CHECK(part.datasets->find("yolo", &info) && info.state == "ready" && !info.labeled_here);

    // 第一次存：转成一份，原来的留着，数据集要再检查一遍。
    part.put("images/2.png", {boxObject(1, {0, 0, 9, 9})});
    CHECK(part.datasets->find("yolo", &info) && info.state == "unchecked" && info.labeled_here &&
          info.file_count == 3);
    CHECK(fileText(root / "original-labels" / "labels" / "1.txt") == "0 0.5 0.5 0.1 0.1");
    CHECK(fileText(root / "original-labels" / "classes.txt") == "hole");
    CHECK(!fs::exists(root / "files" / "labels") && !fs::exists(root / "files" / "classes.txt"));
    CHECK(part.states() == Strings({"images/1.png labeled 1", "images/2.png labeled 1"}));

    // 存到一半断了：新的写好了，旧的还没删完，也没记下 labeled_here。
    writeFile(root / "dataset.json", R"({"kind": "labeled"})");
    writeFile(root / "files" / "1.txt", "0 0.1 0.1 0.1 0.1");
    Labeler again(dir.path, "yolo");
    CHECK(again.states() == part.states());
    again.put("images/2.png", {});
    CHECK(again.states() == Strings({"images/1.png labeled 1", "images/2.png labeled 0"}));
    CHECK(again.datasets->find("yolo", &info) && info.labeled_here && info.file_count == 3);
    CHECK(!fs::exists(root / "original-labels" / "1.txt"));

    // 有人直接换成了别的软件的标注：当成没检查过的。
    writeFile(root / "files" / "annotations.json", R"({"images": []})");
    again.images("dataset_not_ready");
    // 坏了的也不会当成一张都没标。
    writeFile(root / "files" / "annotations.json", R"({"info": {"format": "openinspect.labels"}})");
    again.images("dataset_not_ready");
}

// 几个线程一起标，一张都不丢。
void testConcurrentSaves() {
    TempDir dir;
    Labeler part(dir.path, "a");
    createDataset(*part.datasets, "a", "labeled");
    std::string why;
    for (int i = 0; i < 40; ++i) {
        CHECK(part.datasets->putFile("a", std::to_string(i) + ".png", "x", &why).ok());
    }
    part.putClasses({newClass("孔")});
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            for (int i = t; i < 40; i += 4) {
                part.put(std::to_string(i) + ".png", {boxObject(1, {1, 1, 5, 5})});
            }
        });
    }
    for (auto& thread : threads) thread.join();
    CHECK(Labeler(dir.path, "a").images()["classes"][0]["objects"] == 40);
}

}  // namespace

int main() {
    RUN_TEST(testFreshDataset);
    RUN_TEST(testImportedLabels);
    RUN_TEST(testConcurrentSaves);
    if (g_failures.load() == 0) std::cout << "all oi_station labels tests passed\n";
    return g_failures.load();
}
